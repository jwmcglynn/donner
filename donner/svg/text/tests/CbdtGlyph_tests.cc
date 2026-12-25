#include "donner/svg/text/CbdtGlyph.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <vector>

#include "donner/base/EcsRegistry.h"
#include "donner/svg/resources/FontManager.h"
#include "donner/svg/text/tests/SfntTableTestUtils.h"

namespace donner::svg {
namespace {

using ::testing::Eq;

// Minimal valid 1x1 red RGBA PNG.
constexpr std::array<std::uint8_t, 70> kRed1x1Png = {
    0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A, 0x00, 0x00, 0x00, 0x0D, 0x49, 0x48,
    0x44, 0x52, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x01, 0x08, 0x06, 0x00, 0x00,
    0x00, 0x1F, 0x15, 0xC4, 0x89, 0x00, 0x00, 0x00, 0x0D, 0x49, 0x44, 0x41, 0x54, 0x78,
    0x9C, 0x63, 0xF8, 0xCF, 0xC0, 0xF0, 0x1F, 0x00, 0x05, 0x00, 0x01, 0xFF, 0x89, 0x99,
    0x3D, 0x1D, 0x00, 0x00, 0x00, 0x00, 0x49, 0x45, 0x4E, 0x44, 0xAE, 0x42, 0x60, 0x82,
};

std::vector<std::uint8_t> BaseFontBytes() {
  Registry registry;
  FontManager manager(registry);
  const FontHandle fallback = manager.fallbackFont();
  const auto data = manager.fontData(fallback);
  return std::vector<std::uint8_t>(data.begin(), data.end());
}

std::pair<std::vector<std::uint8_t>, std::vector<std::uint8_t>> BuildCbdtFormat17(
    std::uint16_t glyphId, std::span<const std::uint8_t> png) {
  // CBDT: 4-byte header (3, 0) + format 17 record (5-byte SmallGlyphMetrics + 4-byte len + PNG).
  std::vector<std::uint8_t> cbdt;
  tests::AppendBe16(cbdt, 3u);
  tests::AppendBe16(cbdt, 0u);
  cbdt.push_back(1u);   // height
  cbdt.push_back(1u);   // width
  cbdt.push_back(2u);   // BearingX
  cbdt.push_back(10u);  // BearingY
  cbdt.push_back(12u);  // Advance
  tests::AppendBe32(cbdt, static_cast<std::uint32_t>(png.size()));
  cbdt.insert(cbdt.end(), png.begin(), png.end());
  const std::uint32_t dataLen = static_cast<std::uint32_t>(cbdt.size() - 4u);

  // CBLC: 8-byte header + 48-byte BitmapSize + 8-byte IndexSubTableArray + 16-byte
  // IndexSubTableFormat1 (8-byte header + 2 u32 offsets).
  std::vector<std::uint8_t> cblc;
  tests::AppendBe16(cblc, 3u);  // majorVersion
  tests::AppendBe16(cblc, 0u);  // minorVersion
  tests::AppendBe32(cblc, 1u);  // numSizes

  // BitmapSize (48 bytes)
  tests::AppendBe32(cblc, 56u);        // indexSubTableArrayOffset
  tests::AppendBe32(cblc, 24u);        // indexTablesSize
  tests::AppendBe32(cblc, 1u);         // numberOfIndexSubTables
  tests::AppendBe32(cblc, 0u);         // colorRef
  cblc.resize(cblc.size() + 24u, 0u);  // hori + vert SbitLineMetrics (12 + 12 bytes)
  tests::AppendBe16(cblc, glyphId);    // startGlyphIndex
  tests::AppendBe16(cblc, glyphId);    // endGlyphIndex
  cblc.push_back(16u);                 // ppemX
  cblc.push_back(16u);                 // ppemY
  cblc.push_back(32u);                 // bitDepth
  cblc.push_back(1u);                  // flags (horizontal)
  EXPECT_EQ(cblc.size(), 56u);

  // IndexSubTableArray (8 bytes)
  tests::AppendBe16(cblc, glyphId);  // firstGlyphIndex
  tests::AppendBe16(cblc, glyphId);  // lastGlyphIndex
  tests::AppendBe32(cblc, 8u);       // additionalOffsetToIndexSubtable

  // IndexSubTableFormat1 (16 bytes)
  tests::AppendBe16(cblc, 1u);       // indexFormat = 1
  tests::AppendBe16(cblc, 17u);      // imageFormat = 17 (SmallGlyphMetrics + PNG)
  tests::AppendBe32(cblc, 4u);       // imageDataOffset in CBDT
  tests::AppendBe32(cblc, 0u);       // sbitOffsets[0]
  tests::AppendBe32(cblc, dataLen);  // sbitOffsets[1]

  return {cblc, cbdt};
}

TEST(CbdtGlyphTest, InspectsAndDecodesUntrustedDocumentCbdtPngGlyph) {
  std::vector<std::uint8_t> fontBytes = BaseFontBytes();
  ASSERT_FALSE(fontBytes.empty());

  const auto [cblc, cbdt] = BuildCbdtFormat17(1u, kRed1x1Png);
  fontBytes = tests::WithSfntTable(fontBytes, "CBLC", cblc);
  fontBytes = tests::WithSfntTable(fontBytes, "CBDT", cbdt);

  Registry registry;
  FontManager manager(registry);
  const FontHandle font = manager.loadFontData(fontBytes, FontDataTrust::Untrusted);
  ASSERT_TRUE(static_cast<bool>(font));

  const auto metrics = CbdtGlyphMetrics(manager, font, 1, 0.016f);
  ASSERT_TRUE(metrics.has_value());
  EXPECT_EQ(metrics->width, 1);
  EXPECT_EQ(metrics->height, 1);
  EXPECT_EQ(metrics->rgbaBytes, 4u);

  const auto decoded = DecodeCbdtGlyph(manager, font, 1, 0.016f, *metrics, metrics->rgbaBytes);
  ASSERT_TRUE(decoded.has_value());
  EXPECT_EQ(decoded->width, 1);
  EXPECT_EQ(decoded->height, 1);
  ASSERT_EQ(decoded->rgbaPixels.size(), 4u);
  EXPECT_EQ(decoded->rgbaPixels[0], 0xFFu);
  EXPECT_EQ(decoded->rgbaPixels[1], 0x00u);
  EXPECT_EQ(decoded->rgbaPixels[2], 0x00u);
  EXPECT_EQ(decoded->rgbaPixels[3], 0xFFu);

  // Budget smaller than rgbaBytes fails closed.
  EXPECT_THAT(DecodeCbdtGlyph(manager, font, 1, 0.016f, *metrics, 3u), Eq(std::nullopt));
  // Missing glyph returns nullopt.
  EXPECT_THAT(CbdtGlyphMetrics(manager, font, 2, 0.016f), Eq(std::nullopt));
}

}  // namespace
}  // namespace donner::svg
