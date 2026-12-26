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
  EXPECT_THAT(decoded->rgbaPixels, testing::ElementsAre(0xFFu, 0x00u, 0x00u, 0xFFu));

  // Budget smaller than rgbaBytes fails closed.
  EXPECT_THAT(DecodeCbdtGlyph(manager, font, 1, 0.016f, *metrics, 3u), Eq(std::nullopt));
  // Missing glyph returns nullopt.
  EXPECT_THAT(CbdtGlyphMetrics(manager, font, 2, 0.016f), Eq(std::nullopt));
}

TEST(CbdtGlyphTest, RejectsNonPngPayloadInCbdtFormat17) {
  // Valid 1x1 GIF89a header+bytes (accepted by generic InspectRasterImage, invalid in CBDT).
  constexpr std::array<std::uint8_t, 43> kGif1x1 = {
      0x47, 0x49, 0x46, 0x38, 0x39, 0x61, 0x01, 0x00, 0x01, 0x00, 0x80, 0x00, 0x00, 0xFF, 0x00,
      0x00, 0x00, 0x00, 0x00, 0x21, 0xF9, 0x04, 0x01, 0x00, 0x00, 0x00, 0x00, 0x2C, 0x00, 0x00,
      0x00, 0x00, 0x01, 0x00, 0x01, 0x00, 0x00, 0x02, 0x02, 0x44, 0x01, 0x00, 0x3B,
  };
  std::vector<std::uint8_t> fontBytes = BaseFontBytes();
  ASSERT_FALSE(fontBytes.empty());
  const auto [cblc, cbdt] = BuildCbdtFormat17(1u, kGif1x1);
  fontBytes = tests::WithSfntTable(fontBytes, "CBLC", cblc);
  fontBytes = tests::WithSfntTable(fontBytes, "CBDT", cbdt);
  Registry registry;
  FontManager manager(registry);
  const FontHandle font = manager.loadFontData(fontBytes, FontDataTrust::Untrusted);
  ASSERT_TRUE(static_cast<bool>(font));
  EXPECT_THAT(CbdtGlyphMetrics(manager, font, 1, 0.016f), Eq(std::nullopt));
}

TEST(CbdtGlyphTest, RejectsFormat1AndArrayOffsetOverflows) {
  std::vector<std::uint8_t> fontBytes = BaseFontBytes();
  ASSERT_FALSE(fontBytes.empty());
  auto [cblc, cbdt] = BuildCbdtFormat17(1u, kRed1x1Png);
  // Set imageDataOffset (offset 68 in CBLC) to 0xFFFFFFFFu so imageDataOffset + relStart wraps.
  cblc[68u] = 0xFFu;
  cblc[69u] = 0xFFu;
  cblc[70u] = 0xFFu;
  cblc[71u] = 0xFFu;
  fontBytes = tests::WithSfntTable(fontBytes, "CBLC", cblc);
  fontBytes = tests::WithSfntTable(fontBytes, "CBDT", cbdt);
  Registry registry;
  FontManager manager(registry);
  const FontHandle font = manager.loadFontData(fontBytes, FontDataTrust::Untrusted);
  ASSERT_TRUE(static_cast<bool>(font));
  EXPECT_THAT(CbdtGlyphMetrics(manager, font, 1, 0.016f), Eq(std::nullopt));

  // Set additionalOffsetToIndexSubtable (offset 60 in CBLC) to 0xFFFFFFFFu.
  auto [cblc2, cbdt2] = BuildCbdtFormat17(1u, kRed1x1Png);
  cblc2[60u] = 0xFFu;
  cblc2[61u] = 0xFFu;
  cblc2[62u] = 0xFFu;
  cblc2[63u] = 0xFFu;
  auto fontBytes2 = tests::WithSfntTable(BaseFontBytes(), "CBLC", cblc2);
  fontBytes2 = tests::WithSfntTable(fontBytes2, "CBDT", cbdt2);
  const FontHandle font2 = manager.loadFontData(fontBytes2, FontDataTrust::Untrusted);
  ASSERT_TRUE(static_cast<bool>(font2));
  EXPECT_THAT(CbdtGlyphMetrics(manager, font2, 1, 0.016f), Eq(std::nullopt));
}

TEST(CbdtGlyphTest, RejectsFormat2OverflowAndTruncatedHeader) {
  auto buildFormat2 = [&](std::uint32_t imageSize, bool truncate) {
    std::vector<std::uint8_t> cbdt;
    tests::AppendBe16(cbdt, 3u);
    tests::AppendBe16(cbdt, 0u);
    tests::AppendBe32(cbdt, static_cast<std::uint32_t>(kRed1x1Png.size()));
    cbdt.insert(cbdt.end(), kRed1x1Png.begin(), kRed1x1Png.end());

    std::vector<std::uint8_t> cblc;
    tests::AppendBe16(cblc, 3u);
    tests::AppendBe16(cblc, 0u);
    tests::AppendBe32(cblc, 1u);
    tests::AppendBe32(cblc, 56u);
    tests::AppendBe32(cblc, truncate ? 24u : 28u);
    tests::AppendBe32(cblc, 1u);
    tests::AppendBe32(cblc, 0u);
    cblc.resize(cblc.size() + 24u, 0u);
    tests::AppendBe16(cblc, 1u);
    tests::AppendBe16(cblc, 2u);
    cblc.push_back(16u);
    cblc.push_back(16u);
    cblc.push_back(32u);
    cblc.push_back(1u);
    tests::AppendBe16(cblc, 1u);
    tests::AppendBe16(cblc, 2u);
    tests::AppendBe32(cblc, 8u);
    // IndexSubTableFormat2: header (8) + imageSize (4) + BigGlyphMetrics (8) = 20 bytes.
    tests::AppendBe16(cblc, 2u);
    tests::AppendBe16(cblc, 19u);
    tests::AppendBe32(cblc, 4u);
    tests::AppendBe32(cblc, imageSize);
    cblc.resize(cblc.size() + (truncate ? 4u : 8u), 0u);
    return std::pair{cblc, cbdt};
  };

  Registry registry;
  FontManager manager(registry);

  const auto [cblcOverflow, cbdtOverflow] = buildFormat2(0xFFFFFFFFu, false);
  auto fontOverflowBytes = tests::WithSfntTable(BaseFontBytes(), "CBLC", cblcOverflow);
  fontOverflowBytes = tests::WithSfntTable(fontOverflowBytes, "CBDT", cbdtOverflow);
  const FontHandle fontOverflow = manager.loadFontData(fontOverflowBytes, FontDataTrust::Untrusted);
  ASSERT_TRUE(static_cast<bool>(fontOverflow));
  EXPECT_THAT(CbdtGlyphMetrics(manager, fontOverflow, 2, 0.016f), Eq(std::nullopt));

  const auto [cblcTrunc, cbdtTrunc] =
      buildFormat2(static_cast<std::uint32_t>(4u + kRed1x1Png.size()), true);
  auto fontTruncBytes = tests::WithSfntTable(BaseFontBytes(), "CBLC", cblcTrunc);
  fontTruncBytes = tests::WithSfntTable(fontTruncBytes, "CBDT", cbdtTrunc);
  const FontHandle fontTrunc = manager.loadFontData(fontTruncBytes, FontDataTrust::Untrusted);
  ASSERT_TRUE(static_cast<bool>(fontTrunc));
  EXPECT_THAT(CbdtGlyphMetrics(manager, fontTrunc, 1, 0.016f), Eq(std::nullopt));
}

TEST(CbdtGlyphTest, RejectsTruncatedFormat17And18Slices) {
  auto [cblc, cbdt] = BuildCbdtFormat17(1u, kRed1x1Png);
  // Shorten sbitOffsets[1] (offset 76) to 6 bytes (< 9-byte format 17 header).
  cblc[76u] = 0u;
  cblc[77u] = 0u;
  cblc[78u] = 0u;
  cblc[79u] = 6u;
  Registry registry;
  FontManager manager(registry);
  auto fontBytes = tests::WithSfntTable(BaseFontBytes(), "CBLC", cblc);
  fontBytes = tests::WithSfntTable(fontBytes, "CBDT", cbdt);
  const FontHandle font = manager.loadFontData(fontBytes, FontDataTrust::Untrusted);
  ASSERT_TRUE(static_cast<bool>(font));
  EXPECT_THAT(CbdtGlyphMetrics(manager, font, 1, 0.016f), Eq(std::nullopt));

  // Switch imageFormat to 18 and shorten slice to 10 bytes (< 12-byte format 18 header).
  auto [cblc18, cbdt18] = BuildCbdtFormat17(1u, kRed1x1Png);
  cblc18[67u] = 18u;
  cblc18[76u] = 0u;
  cblc18[77u] = 0u;
  cblc18[78u] = 0u;
  cblc18[79u] = 10u;
  auto fontBytes18 = tests::WithSfntTable(BaseFontBytes(), "CBLC", cblc18);
  fontBytes18 = tests::WithSfntTable(fontBytes18, "CBDT", cbdt18);
  const FontHandle font18 = manager.loadFontData(fontBytes18, FontDataTrust::Untrusted);
  ASSERT_TRUE(static_cast<bool>(font18));
  EXPECT_THAT(CbdtGlyphMetrics(manager, font18, 1, 0.016f), Eq(std::nullopt));
}

}  // namespace
}  // namespace donner::svg
