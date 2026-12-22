#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <fstream>
#include <iterator>
#include <numeric>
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

}  // namespace
}  // namespace donner::svg
