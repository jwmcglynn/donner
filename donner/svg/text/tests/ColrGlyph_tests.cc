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
  EXPECT_DOUBLE_EQ((*layers)[0].glyphFromLayer.data[4], 100.0);
  EXPECT_DOUBLE_EQ((*layers)[0].glyphFromLayer.data[5], -50.0);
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

std::vector<std::uint8_t> BuildColrV1Header(std::uint32_t baseGlyphListOffset,
                                            std::uint32_t layerListOffset) {
  std::vector<std::uint8_t> colr;
  tests::AppendBe16(colr, 1u);
  tests::AppendBe16(colr, 0u);
  tests::AppendBe32(colr, 0u);
  tests::AppendBe32(colr, 0u);
  tests::AppendBe16(colr, 0u);
  tests::AppendBe32(colr, baseGlyphListOffset);
  tests::AppendBe32(colr, layerListOffset);
  tests::AppendBe32(colr, 0u);
  tests::AppendBe32(colr, 0u);
  tests::AppendBe32(colr, 0u);
  return colr;
}

TEST(ColrGlyphTest, RejectsCyclicPaintColrGlyph) {
  std::vector<std::uint8_t> fontBytes = BaseFontBytes();
  ASSERT_FALSE(fontBytes.empty());
  const std::vector<std::uint8_t> cpal = BuildCpalTable({css::RGBA(0xFF, 0x00, 0x00, 0xFF)});
  std::vector<std::uint8_t> colr = BuildColrV1Header(34u, 0u);
  // BaseGlyphList: 1 record for glyph 1 -> PaintColrGlyph(1) at offset 44.
  tests::AppendBe32(colr, 1u);
  tests::AppendBe16(colr, 1u);
  tests::AppendBe32(colr, 10u);
  colr.push_back(11u);
  tests::AppendBe16(colr, 1u);
  fontBytes = tests::WithSfntTable(fontBytes, "CPAL", cpal);
  fontBytes = tests::WithSfntTable(fontBytes, "COLR", colr);
  Registry registry;
  FontManager manager(registry);
  const FontHandle font = manager.loadFontData(fontBytes, FontDataTrust::Untrusted);
  ASSERT_TRUE(static_cast<bool>(font));
  EXPECT_EQ(QueryColrGlyphLayers(manager, font, 1), std::nullopt);
}

TEST(ColrGlyphTest, RejectsCyclicPaintTransform) {
  std::vector<std::uint8_t> fontBytes = BaseFontBytes();
  ASSERT_FALSE(fontBytes.empty());
  const std::vector<std::uint8_t> cpal = BuildCpalTable({css::RGBA(0xFF, 0x00, 0x00, 0xFF)});
  std::vector<std::uint8_t> colr = BuildColrV1Header(34u, 0u);
  tests::AppendBe32(colr, 1u);
  tests::AppendBe16(colr, 1u);
  tests::AppendBe32(colr, 10u);
  // PaintTransform (format 12): self-loop rel=0, affine at +7 (identity).
  colr.push_back(12u);
  AppendBe24(colr, 0u);
  AppendBe24(colr, 7u);
  tests::AppendBe32(colr, 0x00010000u);
  tests::AppendBe32(colr, 0u);
  tests::AppendBe32(colr, 0u);
  tests::AppendBe32(colr, 0x00010000u);
  tests::AppendBe32(colr, 0u);
  tests::AppendBe32(colr, 0u);
  fontBytes = tests::WithSfntTable(fontBytes, "CPAL", cpal);
  fontBytes = tests::WithSfntTable(fontBytes, "COLR", colr);
  Registry registry;
  FontManager manager(registry);
  const FontHandle font = manager.loadFontData(fontBytes, FontDataTrust::Untrusted);
  ASSERT_TRUE(static_cast<bool>(font));
  EXPECT_EQ(QueryColrGlyphLayers(manager, font, 1), std::nullopt);
}

TEST(ColrGlyphTest, RejectsExponentialPaintLayersDagAndZeroCount) {
  std::vector<std::uint8_t> fontBytes = BaseFontBytes();
  ASSERT_FALSE(fontBytes.empty());
  const std::vector<std::uint8_t> cpal = BuildCpalTable({css::RGBA(0xFF, 0x00, 0x00, 0xFF)});
  // Layout: header(34) + BaseGlyphList(10) + LayerList.
  // LayerList has 2 + 13*2 + 1 = 29 entries:
  //   [0]: valid PaintGlyph(2) -> PaintSolid(0, 1.0)
  //   [1]: root of binary diamond DAG (depth 13, 2^14-1 = 16383 visits ending at numLayers=0)
  //   [2*k, 2*k+1]: both point to level k+1 node; level 13 has numLayers=0.
  constexpr std::uint32_t kLevels = 13u;
  constexpr std::uint32_t kLayerListOff = 44u;
  constexpr std::uint32_t kNumLayerEntries = 2u + kLevels * 2u;
  std::vector<std::uint8_t> colr = BuildColrV1Header(34u, kLayerListOff);
  // BaseGlyphList: glyph 1 -> PaintColrLayers(numLayers=2, firstLayer=0) placed after LayerList.
  const std::uint32_t kPayloadStart = kLayerListOff + 4u + kNumLayerEntries * 4u;
  tests::AppendBe32(colr, 1u);
  tests::AppendBe16(colr, 1u);
  tests::AppendBe32(colr, kPayloadStart - 34u);
  ASSERT_EQ(colr.size(), kLayerListOff);

  std::vector<std::uint8_t> payload;
  auto emitLayersNode = [&](std::uint8_t count, std::uint32_t first) {
    const std::uint32_t rel =
        kPayloadStart - kLayerListOff + static_cast<std::uint32_t>(payload.size());
    payload.push_back(1u);
    payload.push_back(count);
    tests::AppendBe32(payload, first);
    return rel;
  };
  const std::uint32_t solidRel =
      kPayloadStart - kLayerListOff + static_cast<std::uint32_t>(payload.size());
  payload.push_back(10u);
  AppendBe24(payload, 6u);
  tests::AppendBe16(payload, 2u);
  payload.push_back(2u);
  tests::AppendBe16(payload, 0u);
  tests::AppendBe16(payload, 0x4000u);

  std::vector<std::uint32_t> levelRels(kLevels + 1u);
  for (std::uint32_t lvl = 0; lvl < kLevels; ++lvl) {
    levelRels[lvl] = emitLayersNode(2u, 2u + lvl * 2u);
  }
  levelRels[kLevels] = emitLayersNode(0u, 0u);

  tests::AppendBe32(colr, kNumLayerEntries);
  tests::AppendBe32(colr, solidRel);
  tests::AppendBe32(colr, levelRels[0]);
  for (std::uint32_t lvl = 0; lvl < kLevels; ++lvl) {
    tests::AppendBe32(colr, levelRels[lvl + 1u]);
    tests::AppendBe32(colr, levelRels[lvl + 1u]);
  }
  ASSERT_EQ(colr.size(), kPayloadStart);
  const std::uint32_t rootRel = static_cast<std::uint32_t>(colr.size() + payload.size()) - 34u;
  colr[34u + 6u] = static_cast<std::uint8_t>((rootRel >> 24u) & 0xFFu);
  colr[34u + 7u] = static_cast<std::uint8_t>((rootRel >> 16u) & 0xFFu);
  colr[34u + 8u] = static_cast<std::uint8_t>((rootRel >> 8u) & 0xFFu);
  colr[34u + 9u] = static_cast<std::uint8_t>(rootRel & 0xFFu);
  colr.insert(colr.end(), payload.begin(), payload.end());
  colr.push_back(1u);
  colr.push_back(2u);
  tests::AppendBe32(colr, 0u);

  fontBytes = tests::WithSfntTable(fontBytes, "CPAL", cpal);
  fontBytes = tests::WithSfntTable(fontBytes, "COLR", colr);
  Registry registry;
  FontManager manager(registry);
  const FontHandle font = manager.loadFontData(fontBytes, FontDataTrust::Untrusted);
  ASSERT_TRUE(static_cast<bool>(font));
  EXPECT_EQ(QueryColrGlyphLayers(manager, font, 1), std::nullopt);
}

TEST(ColrGlyphTest, RejectsPaintColrLayersFirstLayerOverflow) {
  std::vector<std::uint8_t> fontBytes = BaseFontBytes();
  ASSERT_FALSE(fontBytes.empty());
  const std::vector<std::uint8_t> cpal = BuildCpalTable({css::RGBA(0xFF, 0x00, 0x00, 0xFF)});
  std::vector<std::uint8_t> colr = BuildColrV1Header(34u, 44u);
  tests::AppendBe32(colr, 1u);
  tests::AppendBe16(colr, 1u);
  tests::AppendBe32(colr, 18u);  // root at 52
  // LayerList at 44: numLayers = 1, entry[0] = 0.
  tests::AppendBe32(colr, 1u);
  tests::AppendBe32(colr, 0u);
  // PaintColrLayers at 52: numLayers = 1, firstLayer = 0xFFFFFFFFu (wraps 32-bit addition).
  colr.push_back(1u);
  colr.push_back(1u);
  tests::AppendBe32(colr, 0xFFFFFFFFu);
  fontBytes = tests::WithSfntTable(fontBytes, "CPAL", cpal);
  fontBytes = tests::WithSfntTable(fontBytes, "COLR", colr);
  Registry registry;
  FontManager manager(registry);
  const FontHandle font = manager.loadFontData(fontBytes, FontDataTrust::Untrusted);
  ASSERT_TRUE(static_cast<bool>(font));
  EXPECT_EQ(QueryColrGlyphLayers(manager, font, 1), std::nullopt);
}

TEST(ColrGlyphTest, RejectsExcessivePaintDepth) {
  std::vector<std::uint8_t> fontBytes = BaseFontBytes();
  ASSERT_FALSE(fontBytes.empty());
  const std::vector<std::uint8_t> cpal = BuildCpalTable({css::RGBA(0xFF, 0x00, 0x00, 0xFF)});
  std::vector<std::uint8_t> colr = BuildColrV1Header(34u, 0u);
  tests::AppendBe32(colr, 1u);
  tests::AppendBe16(colr, 1u);
  tests::AppendBe32(colr, 10u);
  for (int i = 0; i < 17; ++i) {
    colr.push_back(14u);  // PaintTranslate (8 bytes)
    AppendBe24(colr, 8u);
    tests::AppendBe16(colr, 1u);
    tests::AppendBe16(colr, 0u);
  }
  colr.push_back(10u);
  AppendBe24(colr, 6u);
  tests::AppendBe16(colr, 2u);
  colr.push_back(2u);
  tests::AppendBe16(colr, 0u);
  tests::AppendBe16(colr, 0x4000u);
  fontBytes = tests::WithSfntTable(fontBytes, "CPAL", cpal);
  fontBytes = tests::WithSfntTable(fontBytes, "COLR", colr);
  Registry registry;
  FontManager manager(registry);
  const FontHandle font = manager.loadFontData(fontBytes, FontDataTrust::Untrusted);
  ASSERT_TRUE(static_cast<bool>(font));
  EXPECT_EQ(QueryColrGlyphLayers(manager, font, 1), std::nullopt);
}

TEST(ColrGlyphTest, RejectsExcessiveLayerCount) {
  std::vector<std::uint8_t> fontBytes = BaseFontBytes();
  ASSERT_FALSE(fontBytes.empty());
  const std::vector<std::uint8_t> cpal = BuildCpalTable({css::RGBA(0xFF, 0x00, 0x00, 0xFF)});
  std::vector<std::pair<std::uint16_t, std::uint16_t>> tooMany(1025u, {2u, 0u});
  const std::vector<std::uint8_t> colr = BuildColrV0Table(1u, tooMany);
  fontBytes = tests::WithSfntTable(fontBytes, "CPAL", cpal);
  fontBytes = tests::WithSfntTable(fontBytes, "COLR", colr);
  Registry registry;
  FontManager manager(registry);
  const FontHandle font = manager.loadFontData(fontBytes, FontDataTrust::Untrusted);
  ASSERT_TRUE(static_cast<bool>(font));
  EXPECT_EQ(QueryColrGlyphLayers(manager, font, 1), std::nullopt);
}

TEST(ColrGlyphTest, RejectsHugeWidthDiamondDagWithinBudget) {
  std::vector<std::uint8_t> fontBytes = BaseFontBytes();
  ASSERT_FALSE(fontBytes.empty());
  const std::vector<std::uint8_t> cpal = BuildCpalTable({css::RGBA(0xFF, 0x00, 0x00, 0xFF)});
  // 15 levels of PaintColrLayers(numLayers=255) ending at a PaintSolid leaf (255^15 paths).
  // The total visit cap (4096) must terminate immediately and return nullopt.
  constexpr std::uint32_t kLevels = 15u;
  constexpr std::uint32_t kFanout = 255u;
  constexpr std::uint32_t kLayerListOff = 44u;
  constexpr std::uint32_t kNumLayerEntries = kLevels * kFanout;
  std::vector<std::uint8_t> colr = BuildColrV1Header(34u, kLayerListOff);
  const std::uint32_t kPayloadStart = kLayerListOff + 4u + kNumLayerEntries * 4u;
  std::vector<std::uint8_t> payload;
  std::vector<std::uint32_t> levelRels(kLevels + 1u);
  for (std::uint32_t lvl = 0; lvl < kLevels; ++lvl) {
    levelRels[lvl] = kPayloadStart - kLayerListOff + static_cast<std::uint32_t>(payload.size());
    payload.push_back(1u);
    payload.push_back(static_cast<std::uint8_t>(kFanout));
    tests::AppendBe32(payload, lvl * kFanout);
  }
  levelRels[kLevels] = kPayloadStart - kLayerListOff + static_cast<std::uint32_t>(payload.size());
  payload.push_back(10u);
  AppendBe24(payload, 6u);
  tests::AppendBe16(payload, 2u);
  payload.push_back(2u);
  tests::AppendBe16(payload, 0u);
  tests::AppendBe16(payload, 0x4000u);

  const std::uint32_t rootRel = levelRels[0] + kLayerListOff - 34u;
  tests::AppendBe32(colr, 1u);
  tests::AppendBe16(colr, 1u);
  tests::AppendBe32(colr, rootRel);
  tests::AppendBe32(colr, kNumLayerEntries);
  for (std::uint32_t lvl = 0; lvl < kLevels; ++lvl) {
    for (std::uint32_t i = 0; i < kFanout; ++i) {
      tests::AppendBe32(colr, levelRels[lvl + 1u]);
    }
  }
  colr.insert(colr.end(), payload.begin(), payload.end());
  fontBytes = tests::WithSfntTable(fontBytes, "CPAL", cpal);
  fontBytes = tests::WithSfntTable(fontBytes, "COLR", colr);
  Registry registry;
  FontManager manager(registry);
  const FontHandle font = manager.loadFontData(fontBytes, FontDataTrust::Untrusted);
  ASSERT_TRUE(static_cast<bool>(font));
  EXPECT_EQ(QueryColrGlyphLayers(manager, font, 1), std::nullopt);
}

TEST(ColrGlyphTest, AppliesForegroundAlphaOnPaletteIndex0xFFFF) {
  std::vector<std::uint8_t> fontBytes = BaseFontBytes();
  ASSERT_FALSE(fontBytes.empty());
  const std::vector<std::uint8_t> cpal = BuildCpalTable({css::RGBA(0xFF, 0x00, 0x00, 0xFF)});
  std::vector<std::uint8_t> colr = BuildColrV1Header(34u, 0u);
  tests::AppendBe32(colr, 1u);
  tests::AppendBe16(colr, 1u);
  tests::AppendBe32(colr, 10u);
  colr.push_back(10u);
  AppendBe24(colr, 6u);
  tests::AppendBe16(colr, 2u);
  colr.push_back(2u);
  tests::AppendBe16(colr, 0xFFFFu);
  tests::AppendBe16(colr, 0x2000u);  // 0.5 in F2DOT14
  fontBytes = tests::WithSfntTable(fontBytes, "CPAL", cpal);
  fontBytes = tests::WithSfntTable(fontBytes, "COLR", colr);
  Registry registry;
  FontManager manager(registry);
  const FontHandle font = manager.loadFontData(fontBytes, FontDataTrust::Untrusted);
  ASSERT_TRUE(static_cast<bool>(font));
  const auto layers = QueryColrGlyphLayers(manager, font, 1);
  ASSERT_TRUE(layers.has_value());
  ASSERT_THAT(*layers, SizeIs(1u));
  EXPECT_EQ((*layers)[0].color, std::nullopt);
  EXPECT_DOUBLE_EQ((*layers)[0].foregroundAlpha, 0.5);
}

TEST(ColrGlyphTest, RejectsTransformInsidePaintGlyph) {
  std::vector<std::uint8_t> fontBytes = BaseFontBytes();
  ASSERT_FALSE(fontBytes.empty());
  const std::vector<std::uint8_t> cpal = BuildCpalTable({css::RGBA(0x10, 0xA0, 0x20, 0xFF)});
  std::vector<std::uint8_t> colr = BuildColrV1Header(34u, 0u);
  tests::AppendBe32(colr, 1u);
  tests::AppendBe16(colr, 1u);
  tests::AppendBe32(colr, 10u);
  // PaintGlyph (6 bytes) -> PaintTranslate (8 bytes) -> PaintSolid (5 bytes): paint-only transform.
  colr.push_back(10u);
  AppendBe24(colr, 6u);
  tests::AppendBe16(colr, 2u);
  colr.push_back(14u);
  AppendBe24(colr, 8u);
  tests::AppendBe16(colr, 100u);
  tests::AppendBe16(colr, 0u);
  colr.push_back(2u);
  tests::AppendBe16(colr, 0u);
  tests::AppendBe16(colr, 0x4000u);
  fontBytes = tests::WithSfntTable(fontBytes, "CPAL", cpal);
  fontBytes = tests::WithSfntTable(fontBytes, "COLR", colr);
  Registry registry;
  FontManager manager(registry);
  const FontHandle font = manager.loadFontData(fontBytes, FontDataTrust::Untrusted);
  ASSERT_TRUE(static_cast<bool>(font));
  EXPECT_EQ(QueryColrGlyphLayers(manager, font, 1), std::nullopt);
}

TEST(ColrGlyphTest, RejectsNonZeroClipListOffset) {
  std::vector<std::uint8_t> fontBytes = BaseFontBytes();
  ASSERT_FALSE(fontBytes.empty());
  const std::vector<std::uint8_t> cpal = BuildCpalTable({css::RGBA(0x10, 0xA0, 0x20, 0xFF)});
  std::vector<std::uint8_t> colr = BuildColrV1Header(34u, 0u);
  // Set clipListOffset (byte 22) to a non-zero offset.
  colr[22u] = 0u;
  colr[23u] = 0u;
  colr[24u] = 0u;
  colr[25u] = 44u;
  tests::AppendBe32(colr, 1u);
  tests::AppendBe16(colr, 1u);
  tests::AppendBe32(colr, 10u);
  colr.push_back(10u);
  AppendBe24(colr, 6u);
  tests::AppendBe16(colr, 2u);
  colr.push_back(2u);
  tests::AppendBe16(colr, 0u);
  tests::AppendBe16(colr, 0x4000u);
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
