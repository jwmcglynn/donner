#include "donner/svg/text/OpenTypeSvgGlyph.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <cstdint>
#include <fstream>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "donner/base/EcsRegistry.h"
#include "donner/base/tests/Runfiles.h"
#include "donner/svg/resources/FontManager.h"
#include "donner/svg/text/TextBackendSimple.h"
#include "donner/svg/text/tests/SfntTableTestUtils.h"

namespace donner::svg {
namespace {

std::vector<std::uint8_t> LoadSvgGlyphFont() {
  const std::string filename = Runfiles::instance().Rlocation(
      "third_party/resvg-test-suite/fonts/case-scoped/text/color-font/svg-font/"
      "TwitterColorEmoji.subset.ttf");
  std::ifstream input(filename, std::ios::binary);
  return std::vector<std::uint8_t>(std::istreambuf_iterator<char>(input),
                                   std::istreambuf_iterator<char>());
}

TEST(OpenTypeSvgGlyphTest, JoinedEmojiUsesTheFontsLigatureWithinTheShapingRange) {
  Registry registry;
  FontManager manager(registry);
  const FontHandle font = manager.loadFontData(LoadSvgGlyphFont(), FontDataTrust::Trusted);
  ASSERT_NE(font, FontHandle());
  TextBackendSimple backend(manager, registry);
  const auto shape = [&](std::string_view text) {
    return backend.shapeRun(font, 32.0f, text, 0, text.size(), false, FontVariant::Normal, false);
  };
  constexpr std::string_view kJoined = "🏳️\u200D🌈";
  for (const auto text : {kJoined, std::string_view("🏳\u200D🌈")}) {
    const auto result = shape(text);
    ASSERT_THAT(result.glyphs, testing::SizeIs(1));
    EXPECT_EQ(result.glyphs[0].glyphIndex, 11);
    EXPECT_EQ(result.glyphs[0].cluster, 0u);
    EXPECT_EQ(result.glyphs[0].xAdvance, 32.0);
  }
  const auto separate = shape("🏳🌈");
  ASSERT_THAT(separate.glyphs, testing::SizeIs(2));
  EXPECT_EQ(separate.glyphs[0].glyphIndex, 4);
  EXPECT_EQ(separate.glyphs[1].glyphIndex, 3);
  const auto first =
      backend.shapeRun(font, 32.0f, kJoined, 0, 4, false, FontVariant::Normal, false);
  ASSERT_THAT(first.glyphs, testing::SizeIs(1));
  EXPECT_EQ(first.glyphs[0].glyphIndex, 4);
}

TEST(OpenTypeSvgGlyphTest, LongOrdinaryPrefixDoesNotSpendJoinedGlyphLookupBudget) {
  Registry registry;
  FontManager manager(registry);
  const FontHandle font = manager.loadFontData(LoadSvgGlyphFont(), FontDataTrust::Trusted);
  ASSERT_THAT(font, testing::Ne(FontHandle()));
  TextBackendSimple backend(manager, registry);

  constexpr std::size_t kPrefixGlyphs = 65536;
  std::string text;
  text.reserve(kPrefixGlyphs * 4 + 16);
  for (std::size_t i = 0; i < kPrefixGlyphs; ++i) {
    text += "😁";
  }
  text += "🏳️\u200D🌈";

  const auto result =
      backend.shapeRun(font, 32.0f, text, 0, text.size(), false, FontVariant::Normal, false);
  ASSERT_THAT(result.glyphs, testing::SizeIs(kPrefixGlyphs + 1));
  EXPECT_THAT(result.glyphs.back().glyphIndex, testing::Eq(11));
  EXPECT_THAT(result.glyphs.back().cluster, testing::Eq(kPrefixGlyphs * 4));
}

TEST(OpenTypeSvgGlyphTest, LocatesAndDecodesValidatedDocument) {
  Registry registry;
  FontManager manager(registry);
  const FontHandle font = manager.loadFontData(LoadSvgGlyphFont(), FontDataTrust::Trusted);
  ASSERT_THAT(font, testing::Ne(FontHandle()));

  const std::optional<OpenTypeSvgGlyphMetrics> metrics = QueryOpenTypeSvgGlyph(manager, font, 5);
  ASSERT_THAT(metrics, testing::Optional(testing::_));
  EXPECT_THAT(metrics->unitsPerEm, testing::Eq(2048));
  EXPECT_THAT(metrics->gzipEncoded, testing::IsFalse());
  EXPECT_THAT(metrics->encodedLength, testing::Gt(0u));

  const std::optional<OpenTypeSvgGlyphDocument> document =
      DecodeOpenTypeSvgGlyph(manager, *metrics);
  ASSERT_THAT(document, testing::Optional(testing::_));
  const std::string_view source(reinterpret_cast<const char*>(document->bytes.data()),
                                document->bytes.size());
  EXPECT_THAT(source, testing::StartsWith("<svg"));
  EXPECT_THAT(source, testing::HasSubstr("id=\"glyph5\""));
}

TEST(OpenTypeSvgGlyphTest, RejectsAbsentTamperedAndOverBudgetDocuments) {
  Registry registry;
  FontManager manager(registry);
  const FontHandle font = manager.loadFontData(LoadSvgGlyphFont(), FontDataTrust::Trusted);
  ASSERT_THAT(font, testing::Ne(FontHandle()));
  EXPECT_THAT(QueryOpenTypeSvgGlyph(manager, font, 2), testing::Eq(std::nullopt));

  std::optional<OpenTypeSvgGlyphMetrics> metrics = QueryOpenTypeSvgGlyph(manager, font, 5);
  ASSERT_THAT(metrics, testing::Optional(testing::_));
  EXPECT_THAT(DecodeOpenTypeSvgGlyph(manager, *metrics, metrics->encodedLength - 1),
              testing::Eq(std::nullopt));
  ++metrics->documentOffset;
  EXPECT_THAT(DecodeOpenTypeSvgGlyph(manager, *metrics), testing::Eq(std::nullopt));
}

constexpr std::string_view kSmallGlyph =
    R"svg(<svg xmlns="http://www.w3.org/2000/svg"><rect width="8" height="8"/></svg>)svg";

TEST(OpenTypeSvgGlyphTest, GzipDecodeIsBoundedByDecodedBytes) {
  constexpr std::string_view kHead = R"svg(<svg xmlns="http://www.w3.org/2000/svg"><!--)svg";
  constexpr std::string_view kTail = "--></svg>";
  constexpr std::size_t kSpaces = 100000;
  const std::size_t decodedBytes = kHead.size() + kSpaces + kTail.size();
  const std::vector<std::uint8_t> encoded = tests::GzipWithSpaceRun(kHead, kSpaces, kTail);
  ASSERT_THAT(encoded.size(), testing::Lt(decodedBytes / 64));

  Registry registry;
  FontManager manager(registry);
  const FontHandle font = manager.loadFontData(
      tests::WithSfntTable(
          LoadSvgGlyphFont(), "SVG ",
          tests::SvgGlyphTable(
              5, std::string_view(reinterpret_cast<const char*>(encoded.data()), encoded.size()))),
      FontDataTrust::Trusted);
  ASSERT_THAT(font, testing::Ne(FontHandle()));
  const std::optional<OpenTypeSvgGlyphMetrics> metrics = QueryOpenTypeSvgGlyph(manager, font, 5);
  ASSERT_THAT(metrics, testing::Optional(testing::_));
  EXPECT_THAT(metrics->gzipEncoded, testing::IsTrue());

  const std::optional<OpenTypeSvgGlyphDocument> document =
      DecodeOpenTypeSvgGlyph(manager, *metrics, decodedBytes);
  ASSERT_THAT(document, testing::Optional(testing::_));
  EXPECT_THAT(document->bytes, testing::SizeIs(decodedBytes));
  EXPECT_THAT(DecodeOpenTypeSvgGlyph(manager, *metrics, decodedBytes - 1),
              testing::Eq(std::nullopt));
}

TEST(OpenTypeSvgGlyphTest, UntrustedFontHasNoSvgGlyphDocuments) {
  Registry registry;
  FontManager manager(registry);
  const FontHandle font = manager.loadFontData(LoadSvgGlyphFont(), FontDataTrust::Untrusted);
  ASSERT_THAT(font, testing::Ne(FontHandle()));
  EXPECT_THAT(QueryOpenTypeSvgGlyph(manager, font, 5), testing::Eq(std::nullopt));
}

/// Installs a resolver for one test and restores the previous one afterwards.
class ScopedResolver {
public:
  explicit ScopedResolver(OpenTypeSvgGlyphResolverFn resolver)
      : previous_(SetDefaultOpenTypeSvgGlyphResolver(resolver)) {}
  ~ScopedResolver() { SetDefaultOpenTypeSvgGlyphResolver(previous_); }

  ScopedResolver(const ScopedResolver&) = delete;
  ScopedResolver& operator=(const ScopedResolver&) = delete;
  ScopedResolver(ScopedResolver&&) = delete;
  ScopedResolver& operator=(ScopedResolver&&) = delete;

private:
  OpenTypeSvgGlyphResolverFn previous_;
};

int gResolverCalls = 0;
std::size_t gResolverWorkBytes = 0;

OpenTypeSvgGlyphResolution CountingResolver(Registry&, const FontManager&,
                                            const OpenTypeSvgGlyphMetrics&) {
  ++gResolverCalls;
  return {.eligible = true, .unitsPerEm = 2048, .inkBounds = {}, .workBytes = gResolverWorkBytes};
}

/// A trusted face whose SVG table names one small document for glyphs 1 through \p glyphs.
FontHandle LoadFontWithGlyphDocuments(FontManager& manager, std::uint16_t glyphs,
                                      FontDataTrust trust = FontDataTrust::Trusted) {
  return manager.loadFontData(
      tests::WithSfntTable(LoadSvgGlyphFont(), "SVG ",
                           tests::SvgGlyphTableWithRecords(1, glyphs, kSmallGlyph)),
      trust);
}

TEST(OpenTypeSvgGlyphTest, LookupReadsLogarithmicallyManyRecords) {
  // 65,535 is the largest count the uint16 entry count can hold; 5,000 is past the per-table
  // record cap an earlier whole-table validation needed.
  for (const std::uint16_t records : {std::uint16_t{5000}, std::uint16_t{65535}}) {
    SCOPED_TRACE(testing::Message() << records << " records");
    Registry registry;
    FontManager manager(registry);
    const FontHandle font = LoadFontWithGlyphDocuments(manager, records);
    ASSERT_THAT(font, testing::Ne(FontHandle()));
    for (const int glyph : {1, 5, records / 2, static_cast<int>(records)}) {
      OpenTypeSvgGlyphLookupStats stats;
      EXPECT_THAT(QueryOpenTypeSvgGlyph(manager, font, glyph, &stats),
                  testing::Optional(testing::Field(&OpenTypeSvgGlyphMetrics::glyphIndex, glyph)));
      EXPECT_THAT(stats.recordsRead, testing::AllOf(testing::Ge(1u), testing::Le(17u)));
    }
    // Misses above the last record and below the first one (glyph 0) are bounded too. Past
    // 65,535 the glyph is refused before any record is read.
    for (const int absent : {static_cast<int>(records) + 1, 0}) {
      OpenTypeSvgGlyphLookupStats missing;
      EXPECT_THAT(QueryOpenTypeSvgGlyph(manager, font, absent, &missing), testing::Eq(std::nullopt))
          << "glyph " << absent;
      EXPECT_THAT(missing.recordsRead, testing::Le(17u)) << "glyph " << absent;
      if (absent == 0) {
        EXPECT_THAT(missing.recordsRead, testing::Ge(1u));
      }
    }
  }
}

TEST(OpenTypeSvgGlyphTest, MalformedVisitedRecordEndsTheLookup) {
  std::vector<std::uint8_t> table = tests::SvgGlyphTableWithRecords(1, 3, kSmallGlyph);
  // Invert the glyph range of the middle record, the first one a lookup reads.
  constexpr std::size_t kMiddleRecord = 10 + 2 + 12;
  table[kMiddleRecord + 1] = 9;
  Registry registry;
  FontManager manager(registry);
  const FontHandle font = manager.loadFontData(
      tests::WithSfntTable(LoadSvgGlyphFont(), "SVG ", table), FontDataTrust::Trusted);
  ASSERT_THAT(font, testing::Ne(FontHandle()));
  EXPECT_THAT(QueryOpenTypeSvgGlyph(manager, font, 1), testing::Eq(std::nullopt));
  EXPECT_THAT(QueryOpenTypeSvgGlyph(manager, font, 3), testing::Eq(std::nullopt));
}

TEST(OpenTypeSvgGlyphTest, SelectorResolvesEachGlyphOnceAndOnlyForTrustedDocuments) {
  gResolverCalls = 0;
  gResolverWorkBytes = 0;
  const ScopedResolver scoped(&CountingResolver);
  Registry registry;
  FontManager manager(registry);
  const FontHandle trusted = LoadFontWithGlyphDocuments(manager, 4);
  const FontHandle untrusted = LoadFontWithGlyphDocuments(manager, 4, FontDataTrust::Untrusted);
  ASSERT_THAT(trusted, testing::Ne(FontHandle()));
  ASSERT_THAT(untrusted, testing::Ne(FontHandle()));

  OpenTypeSvgGlyphSelector selector;
  EXPECT_THAT(selector.select(registry, manager, trusted, 2), testing::NotNull());
  EXPECT_THAT(selector.select(registry, manager, trusted, 2), testing::NotNull());
  EXPECT_THAT(gResolverCalls, testing::Eq(1));
  EXPECT_THAT(selector.select(registry, manager, trusted, 5), testing::IsNull())
      << "glyph 5 has no document";
  EXPECT_THAT(selector.select(registry, manager, untrusted, 2), testing::IsNull());
  EXPECT_THAT(gResolverCalls, testing::Eq(1));
}

TEST(OpenTypeSvgGlyphTest, SelectorWithoutAResolverSelectsNothing) {
  const ScopedResolver scoped(nullptr);
  Registry registry;
  FontManager manager(registry);
  const FontHandle font = LoadFontWithGlyphDocuments(manager, 4);
  ASSERT_THAT(font, testing::Ne(FontHandle()));
  OpenTypeSvgGlyphSelector selector;
  EXPECT_THAT(selector.select(registry, manager, font, 2), testing::IsNull());
}

TEST(OpenTypeSvgGlyphTest, SelectorStopsAtTheDistinctGlyphBound) {
  gResolverCalls = 0;
  gResolverWorkBytes = 0;
  const ScopedResolver scoped(&CountingResolver);
  Registry registry;
  FontManager manager(registry);
  const auto bound = static_cast<int>(OpenTypeSvgGlyphSelector::kMaximumDistinctGlyphs);
  const FontHandle font =
      LoadFontWithGlyphDocuments(manager, static_cast<std::uint16_t>(bound + 1));
  ASSERT_THAT(font, testing::Ne(FontHandle()));

  OpenTypeSvgGlyphSelector selector;
  for (int glyph = 1; glyph <= bound; ++glyph) {
    ASSERT_THAT(selector.select(registry, manager, font, glyph), testing::NotNull()) << glyph;
  }
  EXPECT_THAT(selector.select(registry, manager, font, bound + 1), testing::IsNull());
  EXPECT_THAT(gResolverCalls, testing::Eq(bound));
  EXPECT_THAT(selector.select(registry, manager, font, 1), testing::NotNull())
      << "a glyph selected before the bound stays selected";
  EXPECT_THAT(gResolverCalls, testing::Eq(bound));
}

TEST(OpenTypeSvgGlyphTest, SelectorStopsAtTheWorkByteBound) {
  gResolverCalls = 0;
  gResolverWorkBytes = kMaximumOpenTypeSvgGlyphDocumentBytes;
  const ScopedResolver scoped(&CountingResolver);
  Registry registry;
  FontManager manager(registry);
  const auto documents = static_cast<int>(OpenTypeSvgGlyphSelector::kMaximumWorkBytes /
                                          kMaximumOpenTypeSvgGlyphDocumentBytes);
  const FontHandle font =
      LoadFontWithGlyphDocuments(manager, static_cast<std::uint16_t>(documents + 1));
  ASSERT_THAT(font, testing::Ne(FontHandle()));

  OpenTypeSvgGlyphSelector selector;
  for (int glyph = 1; glyph <= documents; ++glyph) {
    ASSERT_THAT(selector.select(registry, manager, font, glyph), testing::NotNull()) << glyph;
  }
  EXPECT_THAT(selector.select(registry, manager, font, documents + 1), testing::IsNull());
  EXPECT_THAT(gResolverCalls, testing::Eq(documents));
}

}  // namespace
}  // namespace donner::svg
