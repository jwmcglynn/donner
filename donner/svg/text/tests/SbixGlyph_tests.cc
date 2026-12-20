#include "donner/svg/text/SbixGlyph.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <fstream>
#include <iterator>
#include <optional>
#include <ostream>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "donner/base/EcsRegistry.h"
#include "donner/base/tests/Runfiles.h"
#include "donner/svg/resources/FontManager.h"
#include "donner/svg/text/TextBackendSimple.h"

namespace donner::svg {

inline void PrintTo(const FontHandle& font, std::ostream* stream) {
  *stream << "FontHandle(entity=" << static_cast<std::uint32_t>(font.entity()) << ")";
}

namespace {

using ::testing::DoubleNear;
using ::testing::ElementsAre;
using ::testing::Eq;
using ::testing::Not;
using ::testing::Optional;
using ::testing::SizeIs;

void AppendU16(std::vector<std::uint8_t>& out, std::uint16_t value) {
  out.push_back(static_cast<std::uint8_t>(value >> 8u));
  out.push_back(static_cast<std::uint8_t>(value));
}

void AppendU32(std::vector<std::uint8_t>& out, std::uint32_t value) {
  AppendU16(out, static_cast<std::uint16_t>(value >> 16u));
  AppendU16(out, static_cast<std::uint16_t>(value));
}

void WriteU16(std::vector<std::uint8_t>& out, std::size_t offset, std::uint16_t value) {
  out[offset] = static_cast<std::uint8_t>(value >> 8u);
  out[offset + 1u] = static_cast<std::uint8_t>(value);
}

void WriteU32(std::vector<std::uint8_t>& out, std::size_t offset, std::uint32_t value) {
  WriteU16(out, offset, static_cast<std::uint16_t>(value >> 16u));
  WriteU16(out, offset + 2u, static_cast<std::uint16_t>(value));
}

std::uint16_t ReadU16(std::span<const std::uint8_t> bytes, std::size_t offset) {
  return static_cast<std::uint16_t>((static_cast<std::uint16_t>(bytes[offset]) << 8u) |
                                    bytes[offset + 1u]);
}

std::uint32_t ReadU32(std::span<const std::uint8_t> bytes, std::size_t offset) {
  return (static_cast<std::uint32_t>(ReadU16(bytes, offset)) << 16u) | ReadU16(bytes, offset + 2u);
}

std::vector<std::uint8_t> LoadSbixFixture() {
  const std::string path = Runfiles::instance().Rlocation(
      "third_party/resvg-test-suite/fonts/case-scoped/text/color-font/sbix/CFF-and-SBIX.otf");
  std::ifstream file(path, std::ios::binary);
  return std::vector<std::uint8_t>(std::istreambuf_iterator<char>(file),
                                   std::istreambuf_iterator<char>());
}

std::optional<std::span<const std::uint8_t>> SfntTable(std::span<const std::uint8_t> font,
                                                       std::string_view tag) {
  if (font.size() < 12u || tag.size() != 4u) {
    return std::nullopt;
  }
  const std::size_t count = ReadU16(font, 4u);
  if (count > (font.size() - 12u) / 16u) {
    return std::nullopt;
  }
  for (std::size_t i = 0; i < count; ++i) {
    const std::size_t record = 12u + i * 16u;
    if (!std::equal(tag.begin(), tag.end(), font.begin() + record)) {
      continue;
    }
    const std::size_t offset = ReadU32(font, record + 8u);
    const std::size_t length = ReadU32(font, record + 12u);
    return offset <= font.size() && length <= font.size() - offset
               ? std::optional(font.subspan(offset, length))
               : std::nullopt;
  }
  return std::nullopt;
}

std::vector<std::uint8_t> FixturePng() {
  const std::vector<std::uint8_t> font = LoadSbixFixture();
  const auto table = SfntTable(font, "sbix");
  if (!table || table->size() < 32u) {
    return {};
  }
  const std::size_t strike = ReadU32(*table, 8u);
  constexpr std::size_t kGlyph = 2u;
  const std::size_t start = strike + ReadU32(*table, strike + 4u + kGlyph * 4u);
  const std::size_t end = strike + ReadU32(*table, strike + 4u + (kGlyph + 1u) * 4u);
  if (start > end || end > table->size() || end - start < 8u) {
    return {};
  }
  return std::vector<std::uint8_t>(table->begin() + start + 8u, table->begin() + end);
}

std::vector<std::uint8_t> TranslucentPng() {
  // One RGBA pixel with straight-alpha bytes (200, 100, 50, 128).
  return {
      0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a, 0x00, 0x00, 0x00, 0x0d, 0x49, 0x48,
      0x44, 0x52, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x01, 0x08, 0x06, 0x00, 0x00,
      0x00, 0x1f, 0x15, 0xc4, 0x89, 0x00, 0x00, 0x00, 0x0d, 0x49, 0x44, 0x41, 0x54, 0x78,
      0x9c, 0x63, 0x38, 0x91, 0x62, 0xd4, 0x00, 0x00, 0x05, 0x35, 0x01, 0xdf, 0x73, 0x62,
      0xe3, 0xdb, 0x00, 0x00, 0x00, 0x00, 0x49, 0x45, 0x4e, 0x44, 0xae, 0x42, 0x60, 0x82,
  };
}

struct Graphic {
  std::int16_t originX = 0;
  std::int16_t originY = 0;
  std::string_view tag;
  std::vector<std::uint8_t> data;
};

struct StrikeSpec {
  std::uint16_t ppem = 0;
  std::vector<std::optional<Graphic>> glyphs;
};

std::vector<std::uint8_t> MakeSbix(std::span<const StrikeSpec> strikes, std::uint16_t flags = 1u) {
  std::vector<std::uint8_t> result;
  AppendU16(result, 1u);
  AppendU16(result, flags);
  AppendU32(result, static_cast<std::uint32_t>(strikes.size()));
  const std::size_t strikeOffsets = result.size();
  result.resize(result.size() + strikes.size() * 4u);
  for (std::size_t strikeIndex = 0; strikeIndex < strikes.size(); ++strikeIndex) {
    WriteU32(result, strikeOffsets + strikeIndex * 4u, static_cast<std::uint32_t>(result.size()));
    const StrikeSpec& strike = strikes[strikeIndex];
    const std::size_t strikeStart = result.size();
    AppendU16(result, strike.ppem);
    AppendU16(result, 72u);
    const std::size_t glyphOffsets = result.size();
    result.resize(result.size() + (strike.glyphs.size() + 1u) * 4u);
    for (std::size_t glyph = 0; glyph < strike.glyphs.size(); ++glyph) {
      WriteU32(result, glyphOffsets + glyph * 4u,
               static_cast<std::uint32_t>(result.size() - strikeStart));
      if (!strike.glyphs[glyph]) {
        continue;
      }
      const Graphic& graphic = *strike.glyphs[glyph];
      AppendU16(result, static_cast<std::uint16_t>(graphic.originX));
      AppendU16(result, static_cast<std::uint16_t>(graphic.originY));
      result.insert(result.end(), graphic.tag.begin(), graphic.tag.end());
      result.insert(result.end(), graphic.data.begin(), graphic.data.end());
    }
    WriteU32(result, glyphOffsets + strike.glyphs.size() * 4u,
             static_cast<std::uint32_t>(result.size() - strikeStart));
  }
  return result;
}

struct TableSpec {
  std::string_view tag;
  std::vector<std::uint8_t> data;
};

std::vector<std::uint8_t> MakeSfnt(std::span<const TableSpec> tables) {
  std::vector<std::uint8_t> result;
  AppendU32(result, 0x4f54544fu);  // OpenType with CFF outlines.
  AppendU16(result, static_cast<std::uint16_t>(tables.size()));
  result.resize(12u, 0u);
  std::size_t dataOffset = 12u + tables.size() * 16u;
  for (const TableSpec& table : tables) {
    result.insert(result.end(), table.tag.begin(), table.tag.end());
    AppendU32(result, 0u);
    AppendU32(result, static_cast<std::uint32_t>(dataOffset));
    AppendU32(result, static_cast<std::uint32_t>(table.data.size()));
    dataOffset += (table.data.size() + 3u) & ~std::size_t{3u};
  }
  for (const TableSpec& table : tables) {
    result.insert(result.end(), table.data.begin(), table.data.end());
    while (result.size() % 4u != 0u) {
      result.push_back(0u);
    }
  }
  return result;
}

std::vector<std::uint8_t> Head() {
  std::vector<std::uint8_t> result(54u, 0u);
  WriteU16(result, 18u, 1000u);
  return result;
}

std::vector<std::uint8_t> Maxp(std::uint16_t numGlyphs) {
  std::vector<std::uint8_t> result;
  AppendU32(result, 0x00005000u);
  AppendU16(result, numGlyphs);
  return result;
}

std::vector<std::uint8_t> Dupe(std::uint16_t target) {
  std::vector<std::uint8_t> result;
  AppendU16(result, target);
  return result;
}

std::vector<std::uint8_t> FontWithSbix(std::vector<std::uint8_t> sbix,
                                       std::vector<TableSpec> outlines = {},
                                       std::uint16_t numGlyphs = 3u) {
  std::vector<TableSpec> tables = {{"CFF ", {1u, 0u, 4u, 4u}},
                                   {"head", Head()},
                                   {"maxp", Maxp(numGlyphs)},
                                   {"sbix", std::move(sbix)}};
  tables.insert(tables.end(), std::make_move_iterator(outlines.begin()),
                std::make_move_iterator(outlines.end()));
  return MakeSfnt(tables);
}

FontHandle LoadTrusted(FontManager& manager, std::vector<std::uint8_t> bytes) {
  const FontHandle font = manager.loadFontData(bytes, FontDataTrust::Trusted);
  EXPECT_THAT(font, testing::Ne(FontHandle()));
  EXPECT_THAT(manager.isValidatedFont(font), testing::IsTrue());
  return font;
}

TEST(SbixGlyph, SelectsLargestStrikeAndPremultipliesExactAdmittedPng) {
  const std::vector<std::uint8_t> png = TranslucentPng();
  const Graphic glyph{3, -4, "png ", png};
  const std::vector<StrikeSpec> strikes = {
      {64u, {std::nullopt, glyph, std::nullopt}},
      {256u, {std::nullopt, glyph, std::nullopt}},
  };
  Registry registry;
  FontManager manager(registry);
  const FontHandle font = LoadTrusted(manager, FontWithSbix(MakeSbix(strikes)));

  const auto metrics = SbixGlyphMetrics(manager, font, 1, 0.064f);
  ASSERT_THAT(metrics, testing::Optional(testing::_));
  EXPECT_EQ(metrics->selectedStrikeIndex, 1);
  EXPECT_EQ(metrics->width, 1);
  EXPECT_EQ(metrics->height, 1);
  EXPECT_EQ(metrics->rgbaBytes, 4u);
  EXPECT_THAT(metrics->bearingX, DoubleNear(0.75, 1e-6));
  EXPECT_THAT(metrics->bearingY, DoubleNear(-0.75, 1e-6));
  EXPECT_THAT(metrics->scale, DoubleNear(0.25, 1e-6));

  const auto bitmap = DecodeSbixGlyph(manager, font, 1, 0.064f, *metrics, metrics->rgbaBytes);
  ASSERT_THAT(bitmap, Optional(testing::Field(&TextBackend::BitmapGlyph::rgbaPixels,
                                              SizeIs(metrics->rgbaBytes))));
  EXPECT_THAT(bitmap->rgbaPixels, ElementsAre(100u, 50u, 25u, 128u));
  EXPECT_THAT(DecodeSbixGlyph(manager, font, 1, 0.064f, *metrics, metrics->rgbaBytes - 1u),
              Eq(std::nullopt));
  auto forged = *metrics;
  ++forged.width;
  EXPECT_THAT(DecodeSbixGlyph(manager, font, 1, 0.064f, forged, metrics->rgbaBytes),
              Eq(std::nullopt));
}

TEST(SbixGlyph, ResolvesBoundedDupeAndFallsBackForCycleUnsupportedOrOverlay) {
  const std::vector<std::uint8_t> png = FixturePng();
  ASSERT_THAT(png, Not(testing::IsEmpty()));
  Registry registry;
  FontManager manager(registry);

  const std::vector<StrikeSpec> duplicate = {{
      64u,
      {std::nullopt, Graphic{5, -7, "dupe", Dupe(2u)}, Graphic{99, 99, "png ", png}},
  }};
  const FontHandle duplicateFont = LoadTrusted(manager, FontWithSbix(MakeSbix(duplicate)));
  constexpr float kScale = 0.064f;
  const auto metrics = SbixGlyphMetrics(manager, duplicateFont, 1, kScale);
  ASSERT_THAT(metrics, testing::Optional(testing::_));
  EXPECT_THAT(metrics->bearingX, DoubleNear(5.0 * 1000.0 / 64.0 * kScale, 1e-6));
  EXPECT_THAT(metrics->bearingY, DoubleNear(57.0 * 1000.0 / 64.0 * kScale, 1e-6));

  const std::vector<StrikeSpec> cycle = {{
      64u,
      {std::nullopt, Graphic{0, 0, "dupe", Dupe(2u)}, Graphic{0, 0, "dupe", Dupe(1u)}},
  }};
  const FontHandle cycleFont = LoadTrusted(manager, FontWithSbix(MakeSbix(cycle)));
  EXPECT_THAT(SbixGlyphMetrics(manager, cycleFont, 1, 0.064f), Eq(std::nullopt));

  std::vector<std::optional<Graphic>> deepGlyphs(34u);
  for (std::uint16_t glyph = 1u; glyph < 33u; ++glyph) {
    deepGlyphs[glyph] = Graphic{0, 0, "dupe", Dupe(static_cast<std::uint16_t>(glyph + 1u))};
  }
  deepGlyphs[33] = Graphic{0, 0, "png ", png};
  const std::vector<StrikeSpec> tooDeep = {{64u, std::move(deepGlyphs)}};
  const FontHandle tooDeepFont = LoadTrusted(manager, FontWithSbix(MakeSbix(tooDeep), {}, 34u));
  EXPECT_THAT(SbixGlyphMetrics(manager, tooDeepFont, 1, 0.064f), Eq(std::nullopt));

  const std::vector<StrikeSpec> unsupported = {{
      64u,
      {std::nullopt, Graphic{0, 0, "jpg ", png}, std::nullopt},
  }};
  const FontHandle unsupportedFont = LoadTrusted(manager, FontWithSbix(MakeSbix(unsupported)));
  EXPECT_THAT(SbixGlyphMetrics(manager, unsupportedFont, 1, 0.064f), Eq(std::nullopt));

  const std::vector<StrikeSpec> ordinary = {{
      64u,
      {std::nullopt, Graphic{0, 0, "png ", png}, std::nullopt},
  }};
  const FontHandle overlayFont = LoadTrusted(manager, FontWithSbix(MakeSbix(ordinary, 3u)));
  EXPECT_THAT(SbixGlyphMetrics(manager, overlayFont, 1, 0.064f), Eq(std::nullopt));
  EXPECT_THAT(SbixGlyphMetrics(manager, duplicateFont, 0, 0.064f), Eq(std::nullopt));

  const FontHandle untrusted = manager.loadFontData(FontWithSbix(MakeSbix(ordinary)));
  ASSERT_THAT(untrusted, testing::Ne(FontHandle()));
  EXPECT_THAT(SbixGlyphMetrics(manager, untrusted, 1, 0.064f), Eq(std::nullopt));
}

TEST(SbixGlyph, AddsTrueTypeContourOriginAndRejectsMalformedLoca) {
  const std::vector<std::uint8_t> png = FixturePng();
  ASSERT_THAT(png, Not(testing::IsEmpty()));
  const std::vector<StrikeSpec> strikes = {{
      64u,
      {std::nullopt, Graphic{0, 0, "png ", png}, std::nullopt},
  }};
  std::vector<std::uint8_t> glyf;
  AppendU16(glyf, 1u);
  AppendU16(glyf, 10u);
  AppendU16(glyf, static_cast<std::uint16_t>(-20));
  AppendU16(glyf, 30u);
  AppendU16(glyf, 40u);
  std::vector<std::uint8_t> loca;
  for (const std::uint16_t offset : {0u, 0u, 5u, 5u}) {
    AppendU16(loca, offset);
  }

  Registry registry;
  FontManager manager(registry);
  const FontHandle font =
      LoadTrusted(manager, FontWithSbix(MakeSbix(strikes), {{"glyf", glyf}, {"loca", loca}}));
  constexpr float kScale = 0.064f;
  const auto metrics = SbixGlyphMetrics(manager, font, 1, kScale);
  ASSERT_THAT(metrics, testing::Optional(testing::_));
  EXPECT_THAT(metrics->bearingX, DoubleNear(10.0 * kScale, 1e-6));
  EXPECT_THAT(metrics->bearingY, DoubleNear((1000.0 - 20.0) * kScale, 1e-6));

  const FontHandle malformed =
      LoadTrusted(manager, FontWithSbix(MakeSbix(strikes), {{"glyf", glyf}}));
  EXPECT_THAT(SbixGlyphMetrics(manager, malformed, 1, 0.064f), Eq(std::nullopt));
}

TEST(SbixGlyph, SimpleBackendPrefersFixtureBitmapOverItsCffOutline) {
  Registry registry;
  FontManager manager(registry);
  const FontHandle font = LoadTrusted(manager, LoadSbixFixture());
  TextBackendSimple backend(manager, registry);
  constexpr std::string_view kText = "A";
  const auto shaped =
      backend.shapeRun(font, 64.0f, kText, 0u, kText.size(), false, FontVariant::Normal, false);
  ASSERT_THAT(shaped.glyphs, SizeIs(1u));
  const int glyph = shaped.glyphs.front().glyphIndex;
  ASSERT_GT(glyph, 0);
  const float scale = backend.scaleForEmToPixels(font, 64.0f);
  EXPECT_THAT(backend.glyphOutline(font, glyph, scale).commands(),
              testing::Not(testing::IsEmpty()));
  const auto metrics = backend.bitmapGlyphMetrics(font, glyph, scale);
  ASSERT_THAT(metrics, testing::Optional(testing::_));
  EXPECT_EQ(metrics->selectedStrikeIndex, 3);
  EXPECT_EQ(metrics->width, 512);
  EXPECT_EQ(metrics->height, 512);
  const auto bitmap = backend.bitmapGlyph(font, glyph, scale, *metrics, metrics->rgbaBytes);
  EXPECT_THAT(bitmap, Optional(testing::Field(&TextBackend::BitmapGlyph::rgbaPixels,
                                              SizeIs(metrics->rgbaBytes))));
}

}  // namespace
}  // namespace donner::svg
