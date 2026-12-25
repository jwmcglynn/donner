#include "donner/svg/text/ColrGlyph.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <cstdint>
#include <vector>

#include "donner/base/EcsRegistry.h"
#include "donner/svg/resources/FontManager.h"
#include "donner/svg/text/tests/SfntTableTestUtils.h"

namespace donner::svg {
namespace {

using ::testing::Eq;
using ::testing::Optional;
using ::testing::SizeIs;

std::vector<std::uint8_t> BaseFontBytes() {
  Registry registry;
  FontManager manager(registry);
  const FontHandle fallback = manager.fallbackFont();
  const auto data = manager.fontData(fallback);
  return std::vector<std::uint8_t>(data.begin(), data.end());
}

std::vector<std::uint8_t> BuildCpalTable(const std::vector<css::RGBA>& colors) {
  std::vector<std::uint8_t> table;
  tests::AppendBe16(table, 0u);                                         // version
  tests::AppendBe16(table, static_cast<std::uint16_t>(colors.size()));  // numPaletteEntries
  tests::AppendBe16(table, 1u);                                         // numPalettes
  tests::AppendBe16(table, static_cast<std::uint16_t>(colors.size()));  // numColorRecords
  tests::AppendBe32(table, 14u);                                        // colorRecordsArrayOffset
  tests::AppendBe16(table, 0u);                                         // colorRecordIndices[0]
  for (const css::RGBA& c : colors) {
    table.push_back(c.b);
    table.push_back(c.g);
    table.push_back(c.r);
    table.push_back(c.a);
  }
  return table;
}

std::vector<std::uint8_t> BuildColrV0Table(
    std::uint16_t baseGlyph, const std::vector<std::pair<std::uint16_t, std::uint16_t>>& layers) {
  std::vector<std::uint8_t> table;
  tests::AppendBe16(table, 0u);                                         // version 0
  tests::AppendBe16(table, 1u);                                         // numBaseGlyphRecords
  tests::AppendBe32(table, 14u);                                        // baseGlyphRecordsOffset
  tests::AppendBe32(table, 20u);                                        // layerRecordsOffset
  tests::AppendBe16(table, static_cast<std::uint16_t>(layers.size()));  // numLayerRecords

  // BaseGlyphRecord (6 bytes)
  tests::AppendBe16(table, baseGlyph);
  tests::AppendBe16(table, 0u);
  tests::AppendBe16(table, static_cast<std::uint16_t>(layers.size()));

  // LayerRecords (4 bytes each)
  for (const auto& [layerGlyph, paletteIndex] : layers) {
    tests::AppendBe16(table, layerGlyph);
    tests::AppendBe16(table, paletteIndex);
  }
  return table;
}

void AppendBe24(std::vector<std::uint8_t>& out, std::uint32_t value) {
  out.push_back(static_cast<std::uint8_t>((value >> 16u) & 0xFFu));
  out.push_back(static_cast<std::uint8_t>((value >> 8u) & 0xFFu));
  out.push_back(static_cast<std::uint8_t>(value & 0xFFu));
}

TEST(ColrGlyphTest, ResolvesColrV0LayersAndForegroundColor) {
  std::vector<std::uint8_t> fontBytes = BaseFontBytes();
  ASSERT_FALSE(fontBytes.empty());

  const std::vector<std::uint8_t> cpal = BuildCpalTable({
      css::RGBA(0xFF, 0x00, 0x00, 0xFF),
      css::RGBA(0x00, 0x80, 0xFF, 0xCC),
  });
  const std::vector<std::uint8_t> colr = BuildColrV0Table(1u, {{2u, 0u}, {3u, 0xFFFFu}, {4u, 1u}});
  fontBytes = tests::WithSfntTable(fontBytes, "CPAL", cpal);
  fontBytes = tests::WithSfntTable(fontBytes, "COLR", colr);

  Registry registry;
  FontManager manager(registry);
  const FontHandle font = manager.loadFontData(fontBytes, FontDataTrust::Untrusted);
  ASSERT_TRUE(static_cast<bool>(font));

  const auto layers = QueryColrGlyphLayers(manager, font, 1);
  ASSERT_TRUE(layers.has_value());
  ASSERT_THAT(*layers, SizeIs(3u));
  EXPECT_EQ((*layers)[0].glyphIndex, 2);
  EXPECT_THAT((*layers)[0].color, Optional(Eq(css::RGBA(0xFF, 0x00, 0x00, 0xFF))));
  EXPECT_EQ((*layers)[1].glyphIndex, 3);
  EXPECT_EQ((*layers)[1].color, std::nullopt);
  EXPECT_EQ((*layers)[2].glyphIndex, 4);
  EXPECT_THAT((*layers)[2].color, Optional(Eq(css::RGBA(0x00, 0x80, 0xFF, 0xCC))));

  // Non-COLR glyph returns nullopt.
  EXPECT_EQ(QueryColrGlyphLayers(manager, font, 2), std::nullopt);
}

TEST(ColrGlyphTest, ResolvesColrV1TranslatedSolidLayer) {
  std::vector<std::uint8_t> fontBytes = BaseFontBytes();
  ASSERT_FALSE(fontBytes.empty());

  const std::vector<std::uint8_t> cpal = BuildCpalTable({css::RGBA(0x10, 0xA0, 0x20, 0xFF)});
  // COLR v1 header (34 bytes) + BaseGlyphList at 34 + PaintTranslate at 44 + PaintGlyph at 52 +
  // PaintSolid at 58.
  std::vector<std::uint8_t> colr;
  tests::AppendBe16(colr, 1u);   // version 1
  tests::AppendBe16(colr, 0u);   // numBaseGlyphRecords
  tests::AppendBe32(colr, 0u);   // baseGlyphRecordsOffset
  tests::AppendBe32(colr, 0u);   // layerRecordsOffset
  tests::AppendBe16(colr, 0u);   // numLayerRecords
  tests::AppendBe32(colr, 34u);  // baseGlyphListOffset
  tests::AppendBe32(colr, 0u);   // layerListOffset
  tests::AppendBe32(colr, 0u);   // clipListOffset
  tests::AppendBe32(colr, 0u);   // varIdxMapOffset
  tests::AppendBe32(colr, 0u);   // itemVariationStoreOffset
  ASSERT_EQ(colr.size(), 34u);

  // BaseGlyphList (10 bytes: numRecords=1, glyphID=1, paintOffset=10 -> absolute 44)
  tests::AppendBe32(colr, 1u);
  tests::AppendBe16(colr, 1u);
  tests::AppendBe32(colr, 10u);
  ASSERT_EQ(colr.size(), 44u);

  // PaintTranslate (format 14, 8 bytes): relOffset=8 -> PaintGlyph at 52, dx=100, dy=-50
  colr.push_back(14u);
  AppendBe24(colr, 8u);
  tests::AppendBe16(colr, 100u);
  tests::AppendBe16(colr, static_cast<std::uint16_t>(-50));
  ASSERT_EQ(colr.size(), 52u);

  // PaintGlyph (format 10, 6 bytes): relOffset=6 -> PaintSolid at 58, glyphID=2
  colr.push_back(10u);
  AppendBe24(colr, 6u);
  tests::AppendBe16(colr, 2u);
  ASSERT_EQ(colr.size(), 58u);

  // PaintSolid (format 2, 5 bytes): paletteIndex=0, alpha=0x4000 (1.0 in F2DOT14)
  colr.push_back(2u);
  tests::AppendBe16(colr, 0u);
  tests::AppendBe16(colr, 0x4000u);

  fontBytes = tests::WithSfntTable(fontBytes, "CPAL", cpal);
  fontBytes = tests::WithSfntTable(fontBytes, "COLR", colr);

  Registry registry;
  FontManager manager(registry);
  const FontHandle font = manager.loadFontData(fontBytes, FontDataTrust::Untrusted);
  ASSERT_TRUE(static_cast<bool>(font));

  const auto layers = QueryColrGlyphLayers(manager, font, 1);
  ASSERT_TRUE(layers.has_value());
  ASSERT_THAT(*layers, SizeIs(1u));
  EXPECT_EQ((*layers)[0].glyphIndex, 2);
  EXPECT_THAT((*layers)[0].color, Optional(Eq(css::RGBA(0x10, 0xA0, 0x20, 0xFF))));
  EXPECT_DOUBLE_EQ((*layers)[0].transform.data[4], 100.0);
  EXPECT_DOUBLE_EQ((*layers)[0].transform.data[5], -50.0);
}

TEST(ColrGlyphTest, RejectsOutOfRangePaletteIndex) {
  std::vector<std::uint8_t> fontBytes = BaseFontBytes();
  ASSERT_FALSE(fontBytes.empty());

  const std::vector<std::uint8_t> cpal = BuildCpalTable({css::RGBA(0xFF, 0x00, 0x00, 0xFF)});
  const std::vector<std::uint8_t> colr = BuildColrV0Table(1u, {{2u, 5u}});
  fontBytes = tests::WithSfntTable(fontBytes, "CPAL", cpal);
  fontBytes = tests::WithSfntTable(fontBytes, "COLR", colr);

  Registry registry;
  FontManager manager(registry);
  const FontHandle font = manager.loadFontData(fontBytes, FontDataTrust::Untrusted);
  ASSERT_TRUE(static_cast<bool>(font));
  EXPECT_EQ(QueryColrGlyphLayers(manager, font, 1), std::nullopt);
}

}  // namespace
}  // namespace donner::svg
