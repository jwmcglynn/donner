#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <cstring>
#include <fstream>
#include <iterator>
#include <numeric>
#include <optional>
#include <string>
#include <vector>

#include "donner/base/EcsRegistry.h"
#include "donner/base/tests/Runfiles.h"
#include "donner/svg/core/FontVariationSettings.h"
#include "donner/svg/resources/FontManager.h"
#include "donner/svg/text/TextBackendFull.h"
#include "donner/svg/text/tests/VariableFontTestUtils.h"

namespace donner::svg {
namespace {

std::vector<uint8_t> LoadVariableFontFixture() {
  const std::string path = Runfiles::instance().Rlocation(
      "third_party/resvg-test-suite/fonts/case-scoped/text/font-variation-settings/"
      "RobotoFlex.subset.ttf");
  std::ifstream file(path, std::ios::binary);
  return std::vector<uint8_t>(std::istreambuf_iterator<char>(file),
                              std::istreambuf_iterator<char>());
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

/// Copies the variable fixture without `HVAR`, so that advances need a glyph load too, and with the
/// given table instead of its own.
std::vector<uint8_t> FixtureWithTable(const char* tag, const std::vector<uint8_t>& replacement) {
  const std::vector<uint8_t> source = LoadVariableFontFixture();
  struct Table {
    std::string tag;
    std::vector<uint8_t> data;
  };
  std::vector<Table> tables = {{tag, replacement}};
  const std::size_t count = ReadBE(source, 4, 2);
  for (std::size_t index = 0; index < count; ++index) {
    const std::size_t record = 12 + index * 16;
    const std::string name(source.begin() + record, source.begin() + record + 4);
    const std::size_t offset = ReadBE(source, record + 8, 4);
    if (name != "HVAR" && name != tag) {
      tables.push_back(
          {name, std::vector<uint8_t>(source.begin() + offset,
                                      source.begin() + offset + ReadBE(source, record + 12, 4))});
    }
  }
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
};

/// `gvar` in which each given glyph has \p tupleCount tuples. Each applies a shared list of
/// \ref kListedPoints deltas while it is active.
std::vector<uint8_t> GvarWithTuples(std::vector<int> glyphs, std::size_t tupleCount,
                                    const TupleOptions& options = {}) {
  const std::size_t headerSize = options.region ? 4 + kAxisCount * 6 : 4;
  std::vector<uint8_t> data;
  AppendBE16(&data, static_cast<uint32_t>(0x8000 | tupleCount));  // Tuples share point numbers.
  AppendBE16(&data, static_cast<uint32_t>(4 + tupleCount * headerSize));  // Data offset.
  for (std::size_t tuple = 0; tuple < tupleCount; ++tuple) {
    AppendBE16(&data, 0);  // Data size, so every tuple reads the same deltas.
    if (!options.region) {
      AppendBE16(&data, 0);  // Shared tuple 0.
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

  const std::vector<uint8_t> source = LoadVariableFontFixture();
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

class UntrustedVariationWork : public testing::Test {
protected:
  /// Loads the fixture with \p tupleCount tuples on `a` and `b`.
  FontHandle load(std::size_t tupleCount, const TupleOptions& options = {},
                  bool narrowWeightAxis = false) {
    const FontHandle plain =
        manager_.loadFontData(LoadVariableFontFixture(), FontDataTrust::Trusted);
    const auto run = backend_.shapeRun(plain, 40.0f, "ab", 0, 2, false, FontVariant::Normal, false);
    EXPECT_THAT(run.glyphs, testing::SizeIs(2));
    if (run.glyphs.size() != 2) {
      return {};
    }
    glyph_ = run.glyphs[0].glyphIndex;
    std::vector<uint8_t> data = FixtureWithTable(
        "gvar", GvarWithTuples({glyph_, run.glyphs[1].glyphIndex}, tupleCount, options));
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

  Registry registry_;
  FontManager manager_{registry_};
  TextBackendFull backend_{manager_, registry_};
  int glyph_ = 0;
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

TEST_F(UntrustedVariationWork, OrdinaryVariableFontMatchesItsTrustedCopy) {
  const std::vector<uint8_t> data = LoadVariableFontFixture();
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
