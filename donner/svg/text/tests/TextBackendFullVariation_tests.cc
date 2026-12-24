#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <cstring>
#include <fstream>
#include <initializer_list>
#include <iterator>
#include <numeric>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "donner/base/EcsRegistry.h"
#include "donner/base/tests/Runfiles.h"
#include "donner/svg/core/FontVariationSettings.h"
#include "donner/svg/resources/FontManager.h"
#include "donner/svg/text/OpenTypeVariations.h"
#include "donner/svg/text/TextBackendFull.h"
#include "donner/svg/text/tests/VariableFontTestUtils.h"

namespace donner::svg {
namespace {

/// The variable fixture. It is read once, because the helpers below look up many tables in it.
const std::vector<uint8_t>& LoadVariableFontFixture() {
  static const std::vector<uint8_t> data = [] {
    const std::string path = Runfiles::instance().Rlocation(
        "third_party/resvg-test-suite/fonts/case-scoped/text/font-variation-settings/"
        "RobotoFlex.subset.ttf");
    std::ifstream file(path, std::ios::binary);
    return std::vector<uint8_t>(std::istreambuf_iterator<char>(file),
                                std::istreambuf_iterator<char>());
  }();
  return data;
}

void AppendBE16(std::vector<uint8_t>* bytes, uint32_t value) {
  bytes->push_back(static_cast<uint8_t>(value >> 8));
  bytes->push_back(static_cast<uint8_t>(value));
}

void AppendBE32(std::vector<uint8_t>* bytes, uint32_t value) {
  AppendBE16(bytes, value >> 16);
  AppendBE16(bytes, value & 0xffff);
}

uint32_t ReadBE(const std::vector<uint8_t>& bytes, std::size_t offset, std::size_t size) {
  uint32_t result = 0;
  for (std::size_t index = 0; index < size; ++index) {
    result = (result << 8) | bytes[offset + index];
  }
  return result;
}

struct Table {
  std::string tag;
  std::vector<uint8_t> data;  ///< Empty to leave the table out.
};

std::vector<uint8_t> FixtureTable(std::string_view tag) {
  const std::vector<uint8_t>& source = LoadVariableFontFixture();
  for (std::size_t record = 12; record < 12 + ReadBE(source, 4, 2) * 16; record += 16) {
    if (std::equal(tag.begin(), tag.end(), source.begin() + record)) {
      const auto begin = source.begin() + ReadBE(source, record + 8, 4);
      return {begin, begin + ReadBE(source, record + 12, 4)};
    }
  }
  return {};
}

/// Copies the variable fixture without `HVAR`, so that advances need a glyph load too, and with the
/// given tables added or instead of its own.
std::vector<uint8_t> FixtureWithTables(std::vector<Table> tables) {
  const std::vector<uint8_t>& source = LoadVariableFontFixture();
  tables.push_back({"HVAR", {}});
  const std::size_t count = ReadBE(source, 4, 2);
  for (std::size_t index = 0; index < count; ++index) {
    const std::size_t record = 12 + index * 16;
    const std::string name(source.begin() + record, source.begin() + record + 4);
    if (std::none_of(tables.begin(), tables.end(),
                     [&](const Table& table) { return table.tag == name; })) {
      tables.push_back({name, FixtureTable(name)});
    }
  }
  std::erase_if(tables, [](const Table& table) { return table.data.empty(); });
  std::sort(tables.begin(), tables.end(),
            [](const Table& a, const Table& b) { return a.tag < b.tag; });
  std::vector<uint8_t> font = {0, 1, 0, 0};
  AppendBE16(&font, static_cast<uint32_t>(tables.size()));
  font.resize(12, 0);
  std::size_t offset = 12 + tables.size() * 16;
  for (const Table& table : tables) {
    font.insert(font.end(), table.tag.begin(), table.tag.end());
    AppendBE32(&font, 0);
    AppendBE32(&font, static_cast<uint32_t>(offset));
    AppendBE32(&font, static_cast<uint32_t>(table.data.size()));
    offset += (table.data.size() + 3) & ~std::size_t{3};
  }
  for (const Table& table : tables) {
    font.insert(font.end(), table.data.begin(), table.data.end());
    font.resize((font.size() + 3) & ~std::size_t{3}, 0);
  }
  return font;
}

constexpr uint32_t kWeightTag = 0x77676874u;
constexpr std::size_t kListedPoints = 20000;

constexpr std::size_t kAxisCount = 13;
constexpr std::size_t kWeightAxis = 1;

/// Normalized 2.14 weights between which a tuple is active.
struct WeightRegion {
  uint16_t start = 0;
  uint16_t peak = 0;
  uint16_t end = 0;
};

struct TupleOptions {
  /// Active region, or every weight above the default when unset.
  std::optional<WeightRegion> region;
  /// Whether each tuple moves the glyph by one unit instead of applying zero deltas.
  bool moveGlyph = false;
  /// Whether each tuple names its own point list instead of using the shared one.
  bool privatePoints = false;
};

/// `gvar` in which each given glyph has \p tupleCount tuples. Each applies a shared list of
/// \ref kListedPoints deltas while it is active.
std::vector<uint8_t> GvarWithTuples(std::vector<int> glyphs, std::size_t tupleCount,
                                    const TupleOptions& options = {}) {
  const std::size_t headerSize = options.region ? 4 + kAxisCount * 6 : 4;
  std::vector<uint8_t> data;
  AppendBE16(&data, static_cast<uint32_t>((options.privatePoints ? 0 : 0x8000) | tupleCount));
  AppendBE16(&data, static_cast<uint32_t>(4 + tupleCount * headerSize));  // Data offset.
  for (std::size_t tuple = 0; tuple < tupleCount; ++tuple) {
    AppendBE16(&data, 0);  // Data size, so every tuple reads the same deltas.
    if (!options.region) {
      AppendBE16(&data, options.privatePoints ? 0x2000 : 0);  // Shared tuple 0.
      continue;
    }
    AppendBE16(&data, 0xc000);  // Embedded peak and intermediate region.
    for (const uint16_t value :
         {options.region->peak, options.region->start, options.region->end}) {
      for (std::size_t axis = 0; axis < kAxisCount; ++axis) {
        AppendBE16(&data, axis == kWeightAxis ? value : 0);
      }
    }
  }
  AppendBE16(&data, 0x8000 | kListedPoints);
  for (std::size_t remaining = kListedPoints; remaining != 0;) {
    const std::size_t run = std::min<std::size_t>(remaining, 128);
    data.push_back(static_cast<uint8_t>(run - 1));
    data.insert(data.end(), run, 0);  // Point 0 each time.
    remaining -= run;
  }
  for (std::size_t remaining = kListedPoints * 2; remaining != 0;) {
    const std::size_t run = std::min<std::size_t>(remaining, 64);
    if (options.moveGlyph) {
      data.push_back(static_cast<uint8_t>(run - 1));
      data.insert(data.end(), run, 1);
    } else {
      data.push_back(static_cast<uint8_t>(0x80 | (run - 1)));  // Zero deltas.
    }
    remaining -= run;
  }
  data.resize((data.size() + 3) & ~std::size_t{3}, 0);

  const std::vector<uint8_t>& source = LoadVariableFontFixture();
  std::size_t glyphCount = 0;
  for (std::size_t record = 12; record < 12 + ReadBE(source, 4, 2) * 16; record += 16) {
    if (std::memcmp(source.data() + record, "maxp", 4) == 0) {
      glyphCount = ReadBE(source, ReadBE(source, record + 8, 4) + 4, 2);
    }
  }
  const std::size_t offsetsSize = (glyphCount + 1) * 4;
  std::vector<uint8_t> gvar;
  AppendBE32(&gvar, 0x00010000);
  AppendBE16(&gvar, kAxisCount);
  AppendBE16(&gvar, 1);                                        // Shared tuple count.
  AppendBE32(&gvar, static_cast<uint32_t>(20 + offsetsSize));  // Shared tuples offset.
  AppendBE16(&gvar, static_cast<uint32_t>(glyphCount));
  AppendBE16(&gvar, 1);  // Long offsets.
  AppendBE32(&gvar, static_cast<uint32_t>(20 + offsetsSize + kAxisCount * 2));
  std::size_t offset = 0;
  for (std::size_t glyph = 0; glyph <= glyphCount; ++glyph) {
    AppendBE32(&gvar, static_cast<uint32_t>(offset));
    if (std::find(glyphs.begin(), glyphs.end(), static_cast<int>(glyph)) != glyphs.end()) {
      offset += data.size();
    }
  }
  for (std::size_t axis = 0; axis < kAxisCount; ++axis) {
    AppendBE16(&gvar, axis == kWeightAxis ? 0x4000 : 0);
  }
  for (std::size_t glyph = 0; glyph < glyphs.size(); ++glyph) {
    gvar.insert(gvar.end(), data.begin(), data.end());
  }
  return gvar;
}

/// Gives the weight axis a range that is narrow for its values: 29999 to 30000 to 30000.01.
void NarrowWeightAxis(std::vector<uint8_t>* font) {
  for (std::size_t record = 12; record < 12 + ReadBE(*font, 4, 2) * 16; record += 16) {
    if (std::memcmp(font->data() + record, "fvar", 4) == 0) {
      std::vector<uint8_t> range;
      AppendBE32(&range, 29999u << 16);
      AppendBE32(&range, 30000u << 16);
      AppendBE32(&range, (30000u << 16) + 655);
      const std::size_t axis = ReadBE(*font, record + 8, 4) + 16 + kWeightAxis * 20;
      std::copy(range.begin(), range.end(), font->begin() + axis + 4);
    }
  }
}

/// `fvar` of the fixture with \p count copies of its first named instance.
std::vector<uint8_t> FvarWithInstances(std::size_t count) {
  std::vector<uint8_t> table = FixtureTable("fvar");
  const std::size_t start = 16 + kAxisCount * 20;
  const std::size_t size = ReadBE(table, 14, 2);
  const std::vector<uint8_t> instance(table.begin() + start, table.begin() + start + size);
  table.resize(start);
  table[12] = static_cast<uint8_t>(count >> 8);
  table[13] = static_cast<uint8_t>(count);
  for (std::size_t index = 0; index < count; ++index) {
    table.insert(table.end(), instance.begin(), instance.end());
  }
  return table;
}

/// `MVAR` with \p valueCount values that each read \p regionCount regions of every axis.
std::vector<uint8_t> MvarWithWork(std::size_t valueCount, std::size_t regionCount) {
  std::vector<uint8_t> table;
  AppendBE32(&table, 0x00010000);
  AppendBE16(&table, 0);
  AppendBE16(&table, 8);  // Value record size.
  AppendBE16(&table, static_cast<uint32_t>(valueCount));
  AppendBE16(&table, static_cast<uint32_t>(12 + valueCount * 8));  // Store offset.
  for (std::size_t value = 0; value < valueCount; ++value) {
    AppendBE32(&table, 0x78686774);  // xhgt
    AppendBE32(&table, 0);           // Subtable 0, row 0.
  }
  const std::size_t regionList = 12;
  const std::size_t data = regionList + 4 + regionCount * kAxisCount * 6;
  AppendBE16(&table, 1);
  AppendBE32(&table, static_cast<uint32_t>(regionList));
  AppendBE16(&table, 1);
  AppendBE32(&table, static_cast<uint32_t>(data));
  AppendBE16(&table, kAxisCount);
  AppendBE16(&table, static_cast<uint32_t>(regionCount));
  table.resize(table.size() + regionCount * kAxisCount * 6, 0);
  AppendBE16(&table, 1);  // One row of byte deltas.
  AppendBE16(&table, 0);
  AppendBE16(&table, static_cast<uint32_t>(regionCount));
  for (std::size_t region = 0; region < regionCount; ++region) {
    AppendBE16(&table, static_cast<uint32_t>(region));
  }
  table.resize(table.size() + regionCount, 0);
  return table;
}

/// `cvar` with \p tupleCount tuples that each add 64 to four control values above the default
/// weight.
std::vector<uint8_t> CvarWithTuples(std::size_t tupleCount) {
  const std::vector<uint8_t> deltas = {0, 0x03, 64, 64, 64, 64};  // Every value, four bytes.
  std::vector<uint8_t> table;
  AppendBE32(&table, 0x00010000);
  AppendBE16(&table, static_cast<uint32_t>(tupleCount));
  AppendBE16(&table, static_cast<uint32_t>(8 + tupleCount * (4 + kAxisCount * 2)));
  for (std::size_t tuple = 0; tuple < tupleCount; ++tuple) {
    AppendBE16(&table, static_cast<uint32_t>(deltas.size()));
    AppendBE16(&table, 0xa000);  // Embedded peak and own point list.
    for (std::size_t axis = 0; axis < kAxisCount; ++axis) {
      AppendBE16(&table, axis == kWeightAxis ? 0x4000 : 0);
    }
  }
  for (std::size_t tuple = 0; tuple < tupleCount; ++tuple) {
    table.insert(table.end(), deltas.begin(), deltas.end());
  }
  return table;
}

/// `glyf` and `loca` of the fixture with \p glyph replaced by one component, \p component.
std::vector<Table> GlyphsWithComposite(int glyph, int component) {
  const std::vector<uint8_t> glyf = FixtureTable("glyf");
  const std::vector<uint8_t> loca = FixtureTable("loca");
  const std::size_t entry = ReadBE(FixtureTable("head"), 50, 2) == 0 ? 2 : 4;
  const auto offset = [&](std::size_t index) {
    return ReadBE(loca, index * entry, entry) * (entry == 2 ? 2u : 1u);
  };
  Table newGlyf{"glyf", {}};
  Table newLoca{"loca", {}};
  for (std::size_t index = 0; index < loca.size() / entry; ++index) {
    const auto begin = static_cast<uint32_t>(newGlyf.data.size());
    entry == 2 ? AppendBE16(&newLoca.data, begin / 2) : AppendBE32(&newLoca.data, begin);
    if (index == loca.size() / entry - 1) {
      break;
    }
    if (static_cast<int>(index) == glyph) {
      const std::size_t component16 = static_cast<std::size_t>(component);
      AppendBE16(&newGlyf.data, 0xffff);
      newGlyf.data.insert(newGlyf.data.end(), glyf.begin() + offset(component16) + 2,
                          glyf.begin() + offset(component16) + 10);  // The component's bounds.
      AppendBE16(&newGlyf.data, 0x0002);  // Last component, byte offsets.
      AppendBE16(&newGlyf.data, static_cast<uint32_t>(component));
      AppendBE16(&newGlyf.data, 0);
    } else {
      newGlyf.data.insert(newGlyf.data.end(), glyf.begin() + offset(index),
                          glyf.begin() + offset(index + 1));
    }
  }
  return {std::move(newGlyf), std::move(newLoca)};
}

FontVariationSettings OneVariation(uint32_t tag, double value) {
  FontVariationSettings settings;
  EXPECT_THAT(settings.set(tag, value), testing::IsTrue());
  return settings;
}

double RunAdvance(const TextBackend::ShapedRun& run) {
  return std::accumulate(
      run.glyphs.begin(), run.glyphs.end(), 0.0,
      [](double sum, const TextBackend::ShapedGlyph& glyph) { return sum + glyph.xAdvance; });
}

TextBackend::ShapedRun Shape(TextBackendFull& backend, FontHandle font,
                             const FontVariationSettings& settings) {
  constexpr std::string_view kText = "Variable";
  return backend.shapeRunWithVariations(font, 40.0f, kText, 0, kText.size(), false,
                                        TextOrientation::Mixed, FontVariant::Normal, false,
                                        settings);
}

TEST(TextBackendFullVariation, VariableAdvancesAndInkMatchRobotoFlexDesignUnits) {
  Registry registry;
  FontManager manager(registry);
  const FontHandle font = manager.loadFontData(LoadVariableFontFixture(), FontDataTrust::Trusted);
  TextBackendFull backend(manager, registry);
  ASSERT_THAT(static_cast<bool>(font), testing::IsTrue());
  tests::ExpectRobotoFlexMetrics(backend, font);
}

TEST(TextBackendFullVariation, GposPairUsesTheSameVariationInstanceAsTheOutlineAndAdvance) {
  Registry registry;
  FontManager manager(registry);
  const FontHandle font = manager.loadFontData(LoadVariableFontFixture(), FontDataTrust::Trusted);
  TextBackendFull backend(manager, registry);
  ASSERT_THAT(static_cast<bool>(font), testing::IsTrue());
  FontVariationSettings settings;
  ASSERT_THAT(settings.set(0x6f70737au, 40.0), testing::IsTrue());
  ASSERT_THAT(settings.set(0x47524144u, -200.0), testing::IsTrue());
  constexpr std::string_view kText = "Grade";
  const auto paired =
      backend.shapeRunWithVariations(font, 40.0f, kText, 0, kText.size(), false,
                                     TextOrientation::Mixed, FontVariant::Normal, false, settings);
  const auto unkerned = backend.shapeRunNoKerningWithVariations(
      font, 40.0f, kText, 0, kText.size(), false, TextOrientation::Mixed, FontVariant::Normal,
      false, settings);
  ASSERT_THAT(paired.glyphs, testing::SizeIs(kText.size()));
  ASSERT_THAT(unkerned.glyphs, testing::SizeIs(kText.size()));
  constexpr double kDesignUnitsPerPixel = 51.2;
  EXPECT_THAT(paired.glyphs[1].xAdvance * kDesignUnitsPerPixel, testing::DoubleNear(580.0, 1.0));
  EXPECT_THAT(unkerned.glyphs[1].xAdvance * kDesignUnitsPerPixel, testing::DoubleNear(617.0, 1.0));
  EXPECT_THAT(backend.crossSpanKernWithVariations(font, 40.0f, font, 40.0f, 'r', 'a', false,
                                                  TextOrientation::Mixed, nullptr, settings) *
                  kDesignUnitsPerPixel,
              testing::DoubleNear(-37.0, 1.0));
}

TEST(TextBackendFullVariation, ShapesAndExtractsOutlinesAtRequestedCoordinatesWithoutStateLeak) {
  Registry registry;
  FontManager manager(registry);
  const FontHandle font = manager.loadFontData(LoadVariableFontFixture(), FontDataTrust::Trusted);
  ASSERT_THAT(static_cast<bool>(font), testing::IsTrue());
  TextBackendFull backend(manager, registry);

  constexpr uint32_t kWeight = 0x77676874u;
  constexpr uint32_t kWidth = 0x77647468u;
  const FontVariationSettings narrow = OneVariation(kWidth, 25.0);
  const FontVariationSettings wide = OneVariation(kWidth, 151.0);
  const FontVariationSettings light = OneVariation(kWeight, 100.0);
  const FontVariationSettings bold = OneVariation(kWeight, 700.0);
  const FontVariationSettings defaults;

  const auto initial = Shape(backend, font, defaults);
  const auto narrowRun = Shape(backend, font, narrow);
  const auto wideRun = Shape(backend, font, wide);
  const auto restored = Shape(backend, font, defaults);
  ASSERT_THAT(initial.glyphs, testing::Not(testing::IsEmpty()));
  EXPECT_THAT(RunAdvance(narrowRun), testing::Ne(RunAdvance(wideRun)));
  EXPECT_THAT(RunAdvance(initial), testing::DoubleEq(RunAdvance(restored)));

  const int glyph = initial.glyphs.front().glyphIndex;
  const float scale = backend.scaleForEmToPixels(font, 40.0f);
  const Path lightOutline = backend.glyphOutlineWithVariations(font, glyph, scale, true, light);
  const Path boldOutline = backend.glyphOutlineWithVariations(font, glyph, scale, true, bold);
  ASSERT_THAT(lightOutline.commands(), testing::Not(testing::IsEmpty()));
  ASSERT_THAT(boldOutline.commands(), testing::Not(testing::IsEmpty()));
  EXPECT_THAT(lightOutline.points(), testing::Not(testing::ElementsAreArray(boldOutline.points())));
}

TEST(TextBackendFullVariation, ClampsCoordinatesToTheFontsDeclaredAxisRange) {
  Registry registry;
  FontManager manager(registry);
  const FontHandle font = manager.loadFontData(LoadVariableFontFixture(), FontDataTrust::Trusted);
  ASSERT_THAT(static_cast<bool>(font), testing::IsTrue());
  TextBackendFull backend(manager, registry);

  constexpr uint32_t kWidth = 0x77647468u;
  const auto declaredMaximum = Shape(backend, font, OneVariation(kWidth, 151.0));
  const auto excessive = Shape(backend, font, OneVariation(kWidth, 1000000.0));
  ASSERT_THAT(declaredMaximum.glyphs, testing::Not(testing::IsEmpty()));
  EXPECT_THAT(RunAdvance(declaredMaximum), testing::DoubleEq(RunAdvance(excessive)));
}

TEST(TextBackendFullVariationTest, DeclaredWeightRangeLimitsOnlyAutomaticWeight) {
  Registry registry;
  FontManager manager(registry);
  css::FontFace face;
  face.familyName = "Limited";
  face.fontWeight = 300;
  face.fontWeightMaximum = 500;
  face.fontWeightDeclared = true;
  css::FontFaceSource source;
  source.kind = css::FontFaceSource::Kind::Data;
  source.payload = std::make_shared<const std::vector<uint8_t>>(LoadVariableFontFixture());
  source.trusted = true;
  face.sources.push_back(std::move(source));
  manager.addFontFace(face);
  const FontHandle font = manager.findFont("Limited");
  ASSERT_THAT(static_cast<bool>(font), testing::IsTrue());
  TextBackendFull backend(manager, registry);
  const auto advance = [&](double weight, bool automatic) {
    FontVariationSettings settings;
    EXPECT_THAT(settings.set(kWeightTag, weight, automatic), testing::IsTrue());
    return RunAdvance(backend.shapeRunWithVariations(font, 40.0f, "Variable", 0, 8, false,
                                                     TextOrientation::Mixed, FontVariant::Normal,
                                                     false, settings));
  };
  EXPECT_THAT(advance(900.0, true), testing::DoubleEq(advance(500.0, false)));
  EXPECT_THAT(advance(900.0, false), testing::Not(testing::DoubleEq(advance(500.0, false))));
}

/// Glyphs that the layout tables below act on.
struct LayoutGlyphs {
  int first = 0;
  int second = 0;
  int mark = 0;
  int varied = 0;
  int substitute = 0;
  int kernLeft = 0;
  int kernRight = 0;
};

struct LayoutOptions {
  /// Regions that adjust the varied kerning.
  std::size_t regions = 1;
  /// Conditions of the weight substitution.
  std::size_t conditions = 1;
  /// Minor version of the `GSUB` feature variations.
  int minorVersion = 0;
};

void AppendAllBE16(std::vector<uint8_t>* bytes, std::initializer_list<int> values) {
  for (const int value : values) {
    AppendBE16(bytes, static_cast<uint32_t>(value) & 0xffff);
  }
}

/// `GDEF` with one mark, a mark filtering set without it, and a store with one row of kerning.
std::vector<uint8_t> LayoutGdef(const LayoutGlyphs& glyphs, std::size_t regions) {
  constexpr int kMarkClass = 3;
  std::vector<uint8_t> table;
  AppendAllBE16(&table, {1, 3, 18, 0, 0, 0, 28, 0, 42});
  AppendAllBE16(&table, {2, 1, glyphs.mark, glyphs.mark, kMarkClass});
  AppendAllBE16(&table, {1, 1, 0, 8, 1, 1, glyphs.first});
  const std::size_t regionList = 12;
  const std::size_t subtable = regionList + 4 + regions * kAxisCount * 6;
  AppendAllBE16(&table, {1, 0, static_cast<int>(regionList), 1});
  AppendBE32(&table, static_cast<uint32_t>(subtable));
  AppendAllBE16(&table, {static_cast<int>(kAxisCount), static_cast<int>(regions)});
  for (std::size_t region = 0; region < regions; ++region) {
    for (std::size_t axis = 0; axis < kAxisCount; ++axis) {
      const int end = axis == kWeightAxis ? 0x4000 : 0;
      AppendAllBE16(&table, {0, end, end});
    }
  }
  const int count = static_cast<int>(regions);
  AppendAllBE16(&table, {1, count, count});
  for (int region = 0; region < count; ++region) {
    AppendBE16(&table, static_cast<uint32_t>(region));
  }
  for (int region = 0; region < count; ++region) {
    AppendAllBE16(&table, {region == 0 ? -300 : 0});
  }
  return table;
}

/// `GPOS` that kerns one pair by a varied amount.
std::vector<uint8_t> LayoutGpos(const LayoutGlyphs& glyphs) {
  constexpr int kAdvanceWithDevice = 0x44;
  std::vector<uint8_t> table;
  AppendAllBE16(&table, {1, 0, 10, 30, 44});
  // Script list, with a default language that uses feature 0.
  AppendAllBE16(&table, {1, 0x4446, 0x4c54, 8, 4, 0, 0, 0xffff, 1, 0});
  // Feature list, with `kern` using lookup 0.
  AppendAllBE16(&table, {1, 0x6b65, 0x726e, 8, 0, 1, 0});
  // Lookup list, with one pair adjustment.
  AppendAllBE16(&table, {1, 4, 2, 0, 1, 8});
  AppendAllBE16(&table, {1, 12, kAdvanceWithDevice, 0, 1, 18});
  AppendAllBE16(&table, {1, 1, glyphs.kernLeft});
  AppendAllBE16(&table, {1, glyphs.kernRight, -100, 8});
  // Row 0 of subtable 0 of the `GDEF` store.
  AppendAllBE16(&table, {0, 0, 0x8000});
  return table;
}

/// `GSUB` that joins the first and second glyphs when the mark between them is ignored, and that
/// replaces the varied glyph at positive weights.
std::vector<uint8_t> LayoutGsub(const LayoutGlyphs& glyphs, const LayoutOptions& options) {
  constexpr int kUseMarkFilteringSet = 0x10;
  std::vector<uint8_t> table;
  AppendAllBE16(&table, {1, 1, 14, 36, 60, 0, 122});
  // Script list, with a default language that uses both features.
  AppendAllBE16(&table, {1, 0x4446, 0x4c54, 8, 4, 0, 0, 0xffff, 2, 0, 1});
  // Feature list, with `liga` using lookup 0, and `rvrn` using none.
  AppendAllBE16(&table, {2, 0x6c69, 0x6761, 14, 0x7276, 0x726e, 20, 0, 1, 0, 0, 0});
  // Lookup list, with a ligature and a single substitution.
  AppendAllBE16(&table, {2, 6, 40});
  AppendAllBE16(&table, {4, kUseMarkFilteringSet, 1, 10, 0});
  AppendAllBE16(&table,
                {1, 18, 1, 8, 1, 4, glyphs.substitute, 2, glyphs.second, 1, 1, glyphs.first});
  AppendAllBE16(&table, {1, 0, 1, 8});
  AppendAllBE16(&table, {2, 8, 1, glyphs.substitute, 1, 1, glyphs.varied});
  // One feature variation record, whose substitution gives `rvrn` lookup 1.
  AppendAllBE16(&table, {1, options.minorVersion, 0, 1, 0, 34, 0, 16});
  AppendAllBE16(&table, {1, 0, 1, 1, 0, 12, 0, 1, 1});
  AppendBE16(&table, static_cast<uint32_t>(options.conditions));
  for (std::size_t index = 0; index < options.conditions; ++index) {
    AppendBE32(&table, static_cast<uint32_t>(2 + options.conditions * 4));
  }
  AppendAllBE16(&table, {1, static_cast<int>(kWeightAxis), 1, 0x4000});
  return table;
}

class UntrustedVariationWork : public testing::Test {
protected:
  /// Loads the fixture with \p tupleCount tuples on `a` and `b`.
  FontHandle load(std::size_t tupleCount, const TupleOptions& options = {},
                  bool narrowWeightAxis = false, const std::vector<Table>& extraTables = {}) {
    const FontHandle plain =
        manager_.loadFontData(LoadVariableFontFixture(), FontDataTrust::Trusted);
    const auto run = backend_.shapeRun(plain, 40.0f, "ab", 0, 2, false, FontVariant::Normal, false);
    EXPECT_THAT(run.glyphs, testing::SizeIs(2));
    if (run.glyphs.size() != 2) {
      return {};
    }
    glyph_ = run.glyphs[0].glyphIndex;
    other_ = run.glyphs[1].glyphIndex;
    std::vector<Table> tables = extraTables;
    tables.push_back({"gvar", GvarWithTuples({glyph_, other_}, tupleCount, options)});
    std::vector<uint8_t> data = FixtureWithTables(std::move(tables));
    if (narrowWeightAxis) {
      NarrowWeightAxis(&data);
    }
    const FontHandle font = manager_.loadFontData(data, FontDataTrust::Untrusted);
    EXPECT_THAT(static_cast<bool>(font), testing::IsTrue());
    return font;
  }

  TextBackend::ShapedRun shape(FontHandle font, std::string_view text,
                               const FontVariationSettings& settings,
                               TextBackend::VariationWork* layout) {
    return backend_.shapeRunWithVariations(font, 40.0f, text, 0, text.size(), false,
                                           TextOrientation::Mixed, FontVariant::Normal, false,
                                           {settings, layout});
  }

  int glyphIndex(std::string_view character) {
    const FontHandle plain =
        manager_.loadFontData(LoadVariableFontFixture(), FontDataTrust::Trusted);
    return shape(plain, character, regular_, nullptr).glyphs.at(0).glyphIndex;
  }

  LayoutGlyphs layoutGlyphs() {
    return {.first = glyphIndex("a"),
            .second = glyphIndex("b"),
            .mark = glyphIndex("i"),
            .varied = glyphIndex("e"),
            .substitute = glyphIndex("l"),
            .kernLeft = glyphIndex("V"),
            .kernRight = glyphIndex("r")};
  }

  FontHandle loadWithLayout(const LayoutGlyphs& glyphs, const LayoutOptions& options) {
    const FontHandle font =
        manager_.loadFontData(FixtureWithTables({{"GDEF", LayoutGdef(glyphs, options.regions)},
                                                 {"GPOS", LayoutGpos(glyphs)},
                                                 {"GSUB", LayoutGsub(glyphs, options)}}),
                              FontDataTrust::Untrusted);
    EXPECT_THAT(static_cast<bool>(font), testing::IsTrue());
    return font;
  }

  static std::vector<int> glyphIndices(const TextBackend::ShapedRun& run) {
    std::vector<int> result;
    for (const auto& glyph : run.glyphs) {
      result.push_back(glyph.glyphIndex);
    }
    return result;
  }

  /// Kerning of the pair in \ref LayoutGpos.
  double kern(FontHandle font, const FontVariationSettings& settings) {
    return RunAdvance(shape(font, "Vr", settings, nullptr)) -
           RunAdvance(shape(font, "V", settings, nullptr)) -
           RunAdvance(shape(font, "r", settings, nullptr));
  }

  Registry registry_;
  FontManager manager_{registry_};
  TextBackendFull backend_{manager_, registry_};
  int glyph_ = 0;
  int other_ = 0;
  const FontVariationSettings regular_ = OneVariation(kWeightTag, 400.0);
  const FontVariationSettings bold_ = OneVariation(kWeightTag, 700.0);
};

TEST_F(UntrustedVariationWork, GlyphOverTheLimitIsNeverLoaded) {
  const FontHandle font = load(/*tupleCount=*/300);
  ASSERT_THAT(static_cast<bool>(font), testing::IsTrue());
  ASSERT_THAT(manager_.isTrustedFont(font), testing::IsFalse());
  ASSERT_THAT(manager_.glyphOutlineComplexity(font, glyph_), testing::Optional(testing::_));
  const float scale = backend_.scaleForEmToPixels(font, 40.0f);

  EXPECT_THAT(backend_.variableGlyphOutlineComplexity(font, glyph_, bold_),
              testing::Eq(std::nullopt));
  EXPECT_THAT(backend_.glyphOutlineWithVariations(font, glyph_, scale, true, bold_).empty(),
              testing::IsTrue());
  TextBackend::VariationWork layout;
  EXPECT_THAT(shape(font, "a", bold_, &layout).glyphs, testing::IsEmpty());
  EXPECT_THAT(layout.budget.rejected, testing::IsTrue());
  EXPECT_THAT(shape(font, "a", bold_, nullptr).glyphs, testing::IsEmpty());
  EXPECT_THAT(backend_.variableGlyphLoadsForTesting(), testing::Eq(0u));

  // The same tuples are inactive at the default weight.
  EXPECT_THAT(backend_.glyphOutlineWithVariations(font, glyph_, scale, true, regular_).empty(),
              testing::IsFalse());
  EXPECT_THAT(shape(font, "a", regular_, nullptr).glyphs, testing::SizeIs(1));
  EXPECT_THAT(backend_.variableGlyphLoadsForTesting(), testing::Eq(2u));
}

/// Every tuple of `a` is over the limit at \p weight. HarfBuzz rounds that weight to a value at
/// which the tuples are inactive, so a load at HarfBuzz's coordinates would differ from what was
/// measured.
struct RoundedWeight {
  double weight;
  WeightRegion region;
  bool narrowAxis;
};

class UntrustedVariationRounding : public UntrustedVariationWork,
                                   public testing::WithParamInterface<RoundedWeight> {};

TEST_P(UntrustedVariationRounding, GlyphIsMeasuredAtTheInstanceThatIsLoaded) {
  const FontHandle font = load(/*tupleCount=*/300, {.region = GetParam().region, .moveGlyph = true},
                               GetParam().narrowAxis);
  ASSERT_THAT(static_cast<bool>(font), testing::IsTrue());
  const FontVariationSettings settings = OneVariation(kWeightTag, GetParam().weight);
  EXPECT_THAT(shape(font, "a", settings, nullptr).glyphs, testing::IsEmpty());
  EXPECT_THAT(backend_.variableGlyphLoadsForTesting(), testing::Eq(0u));

  // `e` has no tuples. Its load is HarfBuzz's first callback, so `a` is measured after it.
  EXPECT_THAT(shape(font, "ea", settings, nullptr).glyphs, testing::IsEmpty());
  EXPECT_THAT(backend_.variableGlyphLoadsForTesting(), testing::Eq(1u));

  const float scale = backend_.scaleForEmToPixels(font, 40.0f);
  EXPECT_THAT(backend_.variableGlyphOutlineComplexity(font, glyph_, settings),
              testing::Eq(std::nullopt));
  EXPECT_THAT(backend_.glyphOutlineWithVariations(font, glyph_, scale, true, settings).empty(),
              testing::IsTrue());
  EXPECT_THAT(backend_.variableGlyphLoadsForTesting(), testing::Eq(1u));
}

INSTANTIATE_TEST_SUITE_P(
    Coordinates, UntrustedVariationRounding,
    testing::Values(
        // FreeType normalizes this weight to 1/65536, which HarfBuzz rounds to the default.
        RoundedWeight{.weight = 400.0092, .region = {0, 1, 2}, .narrowAxis = false},
        // FreeType normalizes this weight to 0.30. As a float it is 30000.0039, or 0.39.
        RoundedWeight{
            .weight = 30000.003, .region = {0x1200, 0x1340, 0x1480}, .narrowAxis = true}));

TEST_F(UntrustedVariationWork, LayoutLoadsEachGlyphOnceAndSharesItsAllowance) {
  const FontHandle font = load(/*tupleCount=*/32);
  ASSERT_THAT(static_cast<bool>(font), testing::IsTrue());
  const auto complexity = backend_.variableGlyphOutlineComplexity(font, glyph_, bold_);
  ASSERT_THAT(complexity, testing::Optional(testing::_));
  ASSERT_THAT(complexity->work, testing::Gt(fonts::kMaximumGlyphOutlineWork / 2));

  TextBackend::VariationWork layout;
  EXPECT_THAT(shape(font, "aa", bold_, &layout).glyphs, testing::SizeIs(2));
  EXPECT_THAT(shape(font, "a", bold_, &layout).glyphs, testing::SizeIs(1));
  EXPECT_THAT(layout.budget.rejected, testing::IsFalse());
  EXPECT_THAT(backend_.variableGlyphLoadsForTesting(), testing::Eq(1u));

  EXPECT_THAT(shape(font, "b", bold_, &layout).glyphs, testing::IsEmpty());
  EXPECT_THAT(layout.budget.rejected, testing::IsTrue());
  EXPECT_THAT(backend_.variableGlyphLoadsForTesting(), testing::Eq(1u));
}

TEST_F(UntrustedVariationWork, CompositeGlyphIncludesItsComponent) {
  ASSERT_THAT(static_cast<bool>(load(/*tupleCount=*/1)), testing::IsTrue());
  const int component = glyph_;
  const int composite = other_;
  const auto loadComposite = [&](std::size_t tupleCount) {
    std::vector<Table> tables = GlyphsWithComposite(composite, component);
    tables.push_back({"gvar", GvarWithTuples({component}, tupleCount)});
    return manager_.loadFontData(FixtureWithTables(std::move(tables)), FontDataTrust::Untrusted);
  };
  const FontHandle within = loadComposite(32);
  const FontHandle over = loadComposite(300);
  ASSERT_THAT(static_cast<bool>(within), testing::IsTrue());
  ASSERT_THAT(static_cast<bool>(over), testing::IsTrue());
  const auto complexity = backend_.variableGlyphOutlineComplexity(within, composite, bold_);
  ASSERT_THAT(complexity, testing::Optional(testing::_));
  EXPECT_THAT(complexity->work, testing::Gt(fonts::kMaximumGlyphOutlineWork / 2));
  EXPECT_THAT(shape(within, "b", bold_, nullptr).glyphs, testing::SizeIs(1));
  EXPECT_THAT(backend_.variableGlyphLoadsForTesting(), testing::Eq(1u));

  EXPECT_THAT(backend_.variableGlyphOutlineComplexity(over, composite, bold_),
              testing::Eq(std::nullopt));
  EXPECT_THAT(shape(over, "b", bold_, nullptr).glyphs, testing::IsEmpty());
  EXPECT_THAT(backend_.variableGlyphLoadsForTesting(), testing::Eq(1u));
}

TEST_F(UntrustedVariationWork, PrivatePointListsCountForEachTuple) {
  const FontHandle within = load(/*tupleCount=*/32, {.privatePoints = true});
  const FontHandle over = load(/*tupleCount=*/300, {.privatePoints = true});
  ASSERT_THAT(static_cast<bool>(within), testing::IsTrue());
  ASSERT_THAT(static_cast<bool>(over), testing::IsTrue());
  const auto complexity = backend_.variableGlyphOutlineComplexity(within, glyph_, bold_);
  ASSERT_THAT(complexity, testing::Optional(testing::_));
  EXPECT_THAT(complexity->work, testing::Gt(fonts::kMaximumGlyphOutlineWork / 2));
  EXPECT_THAT(shape(over, "a", bold_, nullptr).glyphs, testing::IsEmpty());
  EXPECT_THAT(backend_.variableGlyphLoadsForTesting(), testing::Eq(0u));
}

TEST_F(UntrustedVariationWork, VerticalMetricsShareTheAllowance) {
  const auto shapeVertical = [&](FontHandle font, TextBackend::VariationWork* layout) {
    return backend_.shapeRunWithVariations(font, 40.0f, "a", 0, 1, true, TextOrientation::Upright,
                                           FontVariant::Normal, false, {bold_, layout});
  };
  const FontHandle ordinary = load(/*tupleCount=*/1);
  const FontHandle heavy = load(/*tupleCount=*/32);
  ASSERT_THAT(static_cast<bool>(ordinary), testing::IsTrue());
  ASSERT_THAT(static_cast<bool>(heavy), testing::IsTrue());
  TextBackend::VariationWork layout;
  EXPECT_THAT(shapeVertical(ordinary, &layout).glyphs, testing::SizeIs(1));
  const std::size_t loads = backend_.variableGlyphLoadsForTesting();
  // The vertical origin and advance are separate loads, which a layout makes once.
  EXPECT_THAT(loads, testing::Ge(2u));
  EXPECT_THAT(shapeVertical(ordinary, &layout).glyphs, testing::SizeIs(1));
  EXPECT_THAT(backend_.variableGlyphLoadsForTesting(), testing::Eq(loads));

  // One load of this glyph takes more than half of the allowance.
  TextBackend::VariationWork heavyLayout;
  EXPECT_THAT(shapeVertical(heavy, &heavyLayout).glyphs, testing::IsEmpty());
  EXPECT_THAT(heavyLayout.budget.rejected, testing::IsTrue());
  EXPECT_THAT(backend_.variableGlyphLoadsForTesting(), testing::Eq(loads + 1));
}

TEST_F(UntrustedVariationWork, DocumentFontSkipsHintingControlValues) {
  std::vector<uint8_t> controlValues;
  for (int value = 0; value < 4; ++value) {
    AppendBE16(&controlValues, 100);
  }
  const std::vector<uint8_t> with =
      FixtureWithTables({{"cvt ", controlValues}, {"cvar", CvarWithTuples(1000)}});
  const std::vector<uint8_t> without = FixtureWithTables({});
  const FontHandle trusted = manager_.loadFontData(with, FontDataTrust::Trusted);
  const FontHandle document = manager_.loadFontData(with, FontDataTrust::Untrusted);
  const FontHandle plain = manager_.loadFontData(without, FontDataTrust::Untrusted);
  ASSERT_THAT(static_cast<bool>(trusted), testing::IsTrue());
  ASSERT_THAT(static_cast<bool>(document), testing::IsTrue());
  ASSERT_THAT(static_cast<bool>(plain), testing::IsTrue());
  EXPECT_THAT(backend_.appliesControlValueVariationsForTesting(trusted), testing::IsTrue());
  EXPECT_THAT(backend_.appliesControlValueVariationsForTesting(document), testing::IsFalse());

  const auto expected = shape(trusted, "Variable", bold_, nullptr);
  const auto regular = shape(document, "Variable", regular_, nullptr);
  ASSERT_THAT(expected.glyphs, testing::SizeIs(8));
  EXPECT_THAT(RunAdvance(regular), testing::Not(testing::DoubleEq(RunAdvance(expected))));
  const float scale = backend_.scaleForEmToPixels(trusted, 40.0f);
  for (const FontHandle font : {document, plain}) {
    EXPECT_THAT(RunAdvance(shape(font, "Variable", bold_, nullptr)),
                testing::DoubleEq(RunAdvance(expected)));
    for (const auto& glyph : expected.glyphs) {
      EXPECT_THAT(
          backend_.glyphOutlineWithVariations(font, glyph.glyphIndex, scale, true, bold_).points(),
          testing::ElementsAreArray(
              backend_.glyphOutlineWithVariations(trusted, glyph.glyphIndex, scale, true, bold_)
                  .points()));
    }
  }
}

TEST_F(UntrustedVariationWork, SelectingAnInstanceCountsTowardsTheLimits) {
  constexpr std::size_t kSteps = 15 * (1 + 10 * kAxisCount);
  const FontHandle plain =
      manager_.loadFontData(FixtureWithTables({{"MVAR", {}}}), FontDataTrust::Untrusted);
  const FontHandle font = manager_.loadFontData(FixtureWithTables({{"MVAR", MvarWithWork(15, 10)}}),
                                                FontDataTrust::Untrusted);
  ASSERT_THAT(static_cast<bool>(plain), testing::IsTrue());
  ASSERT_THAT(static_cast<bool>(font), testing::IsTrue());
  const std::size_t steps = manager_.variationProfile(font).instanceSteps;
  ASSERT_THAT(steps, testing::Eq(manager_.variationProfile(plain).instanceSteps + kSteps));
  const int glyph = shape(font, "a", regular_, nullptr).glyphs.at(0).glyphIndex;
  // An outline may select the instance twice, and restore the previous one each time.
  EXPECT_THAT(
      backend_.variableGlyphOutlineComplexity(font, glyph, bold_)->work,
      testing::Eq(backend_.variableGlyphOutlineComplexity(plain, glyph, bold_)->work + 4 * kSteps));

  const std::size_t before = backend_.coordinateChangesForTesting(font);
  TextBackend::VariationWork layout;
  constexpr std::size_t kMaximumCalls = fonts::kMaximumGlyphOutlineWork / (2 * kSteps) + 2;
  for (std::size_t call = 0; call < kMaximumCalls && !layout.budget.rejected; ++call) {
    (void)shape(font, "a", bold_, &layout);
    (void)backend_.crossSpanKernWithVariations(font, 40.0f, font, 40.0f, 'a', 'b', false,
                                               TextOrientation::Mixed, nullptr, {bold_, &layout});
  }
  EXPECT_THAT(layout.budget.rejected, testing::IsTrue());
  EXPECT_THAT((backend_.coordinateChangesForTesting(font) - before) * steps,
              testing::Le(fonts::kMaximumGlyphOutlineWork));
}

TEST_F(UntrustedVariationWork, SmallCapsRangesSelectTheInstanceOnce) {
  const FontHandle font = load(/*tupleCount=*/1);
  ASSERT_THAT(static_cast<bool>(font), testing::IsTrue());
  std::string text;
  for (int pair = 0; pair < 100; ++pair) {
    text += "aB";
  }
  const auto smallCaps = [&](const FontVariationSettings& settings) {
    return backend_.shapeRunWithVariations(font, 40.0f, text, 0, text.size(), false,
                                           TextOrientation::Mixed, FontVariant::SmallCaps, false,
                                           settings);
  };
  const std::size_t before = backend_.coordinateChangesForTesting(font);
  const auto run = smallCaps(bold_);
  ASSERT_THAT(run.glyphs, testing::SizeIs(text.size()));
  ASSERT_THAT(run.glyphs[0].fontSizeScale, testing::Lt(1.0f));
  ASSERT_THAT(run.glyphs[1].fontSizeScale, testing::Eq(1.0f));
  EXPECT_THAT(backend_.coordinateChangesForTesting(font), testing::Eq(before + 2));
  EXPECT_THAT(run.glyphs[2].xAdvance, testing::Eq(run.glyphs[0].xAdvance));
  EXPECT_THAT(run.glyphs[3].xAdvance, testing::Eq(run.glyphs[1].xAdvance));
}

TEST_F(UntrustedVariationWork, FontOverALimitDrawsItsDefaultInstance) {
  const auto loadWithInstances = [&](std::size_t count) {
    return manager_.loadFontData(FixtureWithTables({{"fvar", FvarWithInstances(count)}}),
                                 FontDataTrust::Untrusted);
  };
  const FontHandle within = loadWithInstances(1024);
  const FontHandle over = loadWithInstances(1025);
  ASSERT_THAT(static_cast<bool>(within), testing::IsTrue());
  ASSERT_THAT(static_cast<bool>(over), testing::IsTrue());
  const auto regular = shape(within, "Variable", regular_, nullptr);
  const auto bold = shape(within, "Variable", bold_, nullptr);
  ASSERT_THAT(bold.glyphs, testing::SizeIs(8));
  EXPECT_THAT(RunAdvance(bold), testing::Not(testing::DoubleEq(RunAdvance(regular))));
  EXPECT_THAT(AppliedFontVariations(manager_, within, bold_), testing::Eq(bold_));

  EXPECT_THAT(RunAdvance(shape(over, "Variable", bold_, nullptr)),
              testing::DoubleEq(RunAdvance(regular)));
  EXPECT_THAT(AppliedFontVariations(manager_, over, bold_).empty(), testing::IsTrue());
  EXPECT_THAT(backend_.coordinateChangesForTesting(over), testing::Eq(0u));
  const float scale = backend_.scaleForEmToPixels(over, 40.0f);
  const int glyph = regular.glyphs[0].glyphIndex;
  EXPECT_THAT(
      backend_.glyphOutlineWithVariations(over, glyph, scale, true, bold_).points(),
      testing::ElementsAreArray(
          backend_.glyphOutlineWithVariations(within, glyph, scale, true, regular_).points()));
}

TEST_F(UntrustedVariationWork, LayoutTablesVaryWithinTheLimits) {
  const LayoutGlyphs glyphs = layoutGlyphs();
  const FontHandle font = loadWithLayout(glyphs, {.regions = 64});
  ASSERT_THAT(manager_.variationProfile(font).canVary, testing::IsTrue());
  EXPECT_THAT(glyphIndices(shape(font, "e", regular_, nullptr)),
              testing::ElementsAre(glyphs.varied));
  EXPECT_THAT(glyphIndices(shape(font, "e", bold_, nullptr)),
              testing::ElementsAre(glyphs.substitute));
  const double regularKern = kern(font, regular_);
  EXPECT_THAT(regularKern, testing::Lt(0.0));
  EXPECT_THAT(kern(font, bold_), testing::Lt(regularKern));
  EXPECT_THAT(glyphIndices(shape(font, "aib", bold_, nullptr)),
              testing::ElementsAre(glyphs.substitute, glyphs.mark));
}

TEST_F(UntrustedVariationWork, LayoutTablesOverALimitKeepTheirOtherData) {
  const LayoutGlyphs glyphs = layoutGlyphs();
  const FontHandle within = loadWithLayout(glyphs, {});
  for (const LayoutOptions& options :
       {LayoutOptions{.regions = 65}, LayoutOptions{.conditions = 1023}}) {
    SCOPED_TRACE(testing::Message()
                 << options.regions << " regions, " << options.conditions << " conditions");
    const FontHandle over = loadWithLayout(glyphs, options);
    ASSERT_THAT(manager_.variationProfile(over).canVary, testing::IsFalse());
    for (const std::string text : {"e", "ab", "aib", "Vr", "Variable"}) {
      const auto expected = shape(within, text, regular_, nullptr);
      const auto actual = shape(over, text, bold_, nullptr);
      EXPECT_THAT(glyphIndices(actual), testing::ElementsAreArray(glyphIndices(expected))) << text;
      EXPECT_THAT(RunAdvance(actual), testing::DoubleEq(RunAdvance(expected))) << text;
    }
    EXPECT_THAT(glyphIndices(shape(over, "aib", bold_, nullptr)),
                testing::ElementsAre(glyphs.substitute, glyphs.mark));
    EXPECT_THAT(kern(over, bold_), testing::DoubleNear(kern(within, regular_), 1e-9));
    EXPECT_THAT(kern(over, bold_), testing::Lt(0.0));
  }
}

TEST_F(UntrustedVariationWork, SubstitutionsStayWithoutConditionsOfSingleLookups) {
  const LayoutGlyphs glyphs = layoutGlyphs();
  const FontHandle font = loadWithLayout(glyphs, {.minorVersion = 1});
  EXPECT_THAT(glyphIndices(shape(font, "e", regular_, nullptr)),
              testing::ElementsAre(glyphs.varied));
  EXPECT_THAT(glyphIndices(shape(font, "e", bold_, nullptr)),
              testing::ElementsAre(glyphs.substitute));
}

TEST_F(UntrustedVariationWork, VariedPositionsCountTowardsTheLimits) {
  constexpr std::size_t kRegions = 50;
  const FontHandle font = loadWithLayout(layoutGlyphs(), {.regions = kRegions});
  const std::string text(1000, 'V');
  TextBackend::VariationWork layout;
  constexpr std::size_t kMaximumCalls = fonts::kMaximumGlyphOutlineWork / (kRegions * 1000) + 1;
  std::size_t calls = 0;
  while (calls <= kMaximumCalls && !layout.budget.rejected) {
    (void)shape(font, text, bold_, &layout);
    ++calls;
  }
  EXPECT_THAT(layout.budget.rejected, testing::IsTrue());
  EXPECT_THAT(calls, testing::Gt(kMaximumCalls / 2));
}

TEST_F(UntrustedVariationWork, EmptyMetricsVariationsLeaveTheFontVariable) {
  const std::vector<uint8_t> empty = {0, 1, 0, 0, 0, 0, 0, 8, 0, 0, 0, 0};
  const FontHandle font =
      manager_.loadFontData(FixtureWithTables({{"MVAR", empty}}), FontDataTrust::Untrusted);
  const FontHandle without =
      manager_.loadFontData(FixtureWithTables({{"MVAR", {}}}), FontDataTrust::Untrusted);
  ASSERT_THAT(static_cast<bool>(font), testing::IsTrue());
  ASSERT_THAT(static_cast<bool>(without), testing::IsTrue());
  const double bold = RunAdvance(shape(font, "Variable", bold_, nullptr));
  EXPECT_THAT(bold, testing::DoubleEq(RunAdvance(shape(without, "Variable", bold_, nullptr))));
  EXPECT_THAT(bold, testing::Not(
                        testing::DoubleEq(RunAdvance(shape(font, "Variable", regular_, nullptr)))));
}

TEST_F(UntrustedVariationWork, OrdinaryVariableFontMatchesItsTrustedCopy) {
  const std::vector<uint8_t>& data = LoadVariableFontFixture();
  const FontHandle trusted = manager_.loadFontData(data, FontDataTrust::Trusted);
  const FontHandle untrusted = manager_.loadFontData(data, FontDataTrust::Untrusted);
  ASSERT_THAT(static_cast<bool>(trusted), testing::IsTrue());
  ASSERT_THAT(static_cast<bool>(untrusted), testing::IsTrue());
  TextBackend::VariationWork layout;
  const auto expected = shape(trusted, "Variable", bold_, nullptr);
  const auto actual = shape(untrusted, "Variable", bold_, &layout);
  ASSERT_THAT(actual.glyphs, testing::SizeIs(8));
  EXPECT_THAT(RunAdvance(actual), testing::DoubleEq(RunAdvance(expected)));
  const int glyph = actual.glyphs[0].glyphIndex;
  const float scale = backend_.scaleForEmToPixels(trusted, 40.0f);
  EXPECT_THAT(
      backend_.glyphOutlineWithVariations(untrusted, glyph, scale, true, bold_).points(),
      testing::ElementsAreArray(
          backend_.glyphOutlineWithVariations(trusted, glyph, scale, true, bold_).points()));
}

}  // namespace
}  // namespace donner::svg
