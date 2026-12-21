#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "donner/base/Transform.h"
#include "donner/base/tests/Runfiles.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/parser/SVGParser.h"
#include "donner/svg/renderer/OpenTypeSvgGlyphRenderer.h"
#include "donner/svg/renderer/tests/RendererTestBackend.h"
#include "donner/svg/resources/FontManager.h"
#include "donner/svg/text/tests/SfntTableTestUtils.h"

/// Bounds of the glyph documents and resolutions one host document keeps, and the guard against
/// nested glyph-document work.
namespace donner::svg {
namespace {

std::vector<std::uint8_t> LoadSvgGlyphRendererFont() {
  const std::string filename = Runfiles::instance().Rlocation(
      "third_party/resvg-test-suite/fonts/case-scoped/text/color-font/svg-font/"
      "TwitterColorEmoji.subset.ttf");
  std::ifstream input(filename, std::ios::binary);
  return std::vector<std::uint8_t>(std::istreambuf_iterator<char>(input),
                                   std::istreambuf_iterator<char>());
}

SVGDocument MakeHostDocument() {
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  auto parsed = parser::SVGParser::ParseSVG(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="96" height="96"/>)svg", warnings);
  EXPECT_THAT(parsed.hasError(), testing::IsFalse());
  return std::move(parsed.result());
}

FontManager& HostFontManager(Registry& registry) {
  return registry.ctx().contains<FontManager>() ? registry.ctx().get<FontManager>()
                                                : registry.ctx().emplace<FontManager>(registry);
}

OpenTypeSvgGlyphContextPaint BlackGlyphContext() {
  const css::RGBA black(0, 0, 0, 255);
  return OpenTypeSvgGlyphContextPaint{
      .fill = PaintServer::Solid(css::Color(black)),
      .stroke = PaintServer::None(),
      .currentColor = black,
  };
}

/// A shared glyph document with a square for each of glyphs 1 through \p glyphs, after
/// \p extraElements unreferenced squares that only add retained style and geometry, and one
/// unreferenced square whose dash list holds \p dashEntries lengths when that is nonzero.
std::string SharedGlyphDocument(int glyphs, std::size_t extraElements = 0,
                                std::size_t dashEntries = 0) {
  std::string source = R"svg(<svg xmlns="http://www.w3.org/2000/svg">)svg";
  for (std::size_t element = 0; element < extraElements; ++element) {
    source += R"svg(<rect x="1" y="2" width="3" height="4" style="fill: red; stroke: blue"/>)svg";
  }
  if (dashEntries != 0) {
    source += R"svg(<rect width="3" height="4" stroke-dasharray=")svg";
    for (std::size_t entry = 0; entry < dashEntries; ++entry) {
      source += "1 ";
    }
    source += R"svg("/>)svg";
  }
  for (int glyph = 1; glyph <= glyphs; ++glyph) {
    source += "<rect id=\"glyph" + std::to_string(glyph) + R"svg(" width="8" height="8"/>)svg";
  }
  return source + "</svg>";
}

/// A trusted face whose SVG table points glyphs 1 through \p glyphs at the one document
/// \p source.
FontHandle LoadSharedDocumentFont(FontManager& fontManager, int glyphs, std::string_view source) {
  return fontManager.loadFontData(
      tests::WithSfntTable(
          LoadSvgGlyphRendererFont(), "SVG ",
          tests::SvgGlyphTableWithRecords(1, static_cast<std::uint16_t>(glyphs), source)),
      FontDataTrust::Trusted);
}

TEST(OpenTypeSvgGlyphRendererTest, HostKeepsAtMostTheDocumentBoundOfParsedDocuments) {
  constexpr int kGlyphs = static_cast<int>(OpenTypeSvgGlyphLimits::kMaximumCachedDocuments) + 6;
  SVGDocument document = MakeHostDocument();
  Registry& registry = document.registry();
  FontManager& fontManager = HostFontManager(registry);
  const FontHandle font =
      LoadSharedDocumentFont(fontManager, kGlyphs, SharedGlyphDocument(kGlyphs));
  ASSERT_THAT(font, testing::Ne(FontHandle()));
  for (int glyph = 1; glyph <= kGlyphs; ++glyph) {
    ASSERT_THAT(ResolveOpenTypeSvgGlyphDocument(registry, fontManager, font, glyph).eligible,
                testing::IsTrue())
        << "glyph " << glyph;
    EXPECT_THAT(
        OpenTypeSvgGlyphCacheUsageForTesting(registry).documents,
        testing::Eq(std::min<std::size_t>(glyph, OpenTypeSvgGlyphLimits::kMaximumCachedDocuments)));
  }
  EXPECT_THAT(OpenTypeSvgGlyphCacheUsageForTesting(registry).resolutions,
              testing::Eq(static_cast<std::size_t>(kGlyphs)));
}

TEST(OpenTypeSvgGlyphRendererTest, HostKeepsParsedDocumentsWithinTheRetainedByteBound) {
  constexpr int kGlyphs = 22;
  // About 138 bytes each, so a document retains about 3.6 MB, under every per-document bound. One
  // long dash list retains as much as a thousand styled squares at a fraction of the parsing.
  constexpr std::size_t kDashEntries = 26000;
  SVGDocument document = MakeHostDocument();
  Registry& registry = document.registry();
  FontManager& fontManager = HostFontManager(registry);
  const std::string source = SharedGlyphDocument(kGlyphs, 0, kDashEntries);
  ASSERT_THAT(source.size(), testing::Lt(std::size_t{1024 * 1024}));
  const FontHandle font = LoadSharedDocumentFont(fontManager, kGlyphs, source);
  ASSERT_THAT(font, testing::Ne(FontHandle()));

  ASSERT_THAT(ResolveOpenTypeSvgGlyphDocument(registry, fontManager, font, 1).eligible,
              testing::IsTrue());
  const std::size_t perDocument = OpenTypeSvgGlyphCacheUsageForTesting(registry).retainedBytes;
  // Each document retains enough that the byte bound, not the count bound, applies first.
  ASSERT_THAT(perDocument * (kGlyphs - 2),
              testing::Gt(OpenTypeSvgGlyphLimits::kMaximumCachedRetainedBytes))
      << "one document retains " << perDocument << " bytes";
  for (int glyph = 2; glyph <= kGlyphs; ++glyph) {
    ASSERT_THAT(ResolveOpenTypeSvgGlyphDocument(registry, fontManager, font, glyph).eligible,
                testing::IsTrue())
        << "glyph " << glyph << " after one document retaining " << perDocument << " bytes";
    const OpenTypeSvgGlyphCacheUsage usage = OpenTypeSvgGlyphCacheUsageForTesting(registry);
    EXPECT_THAT(usage.retainedBytes,
                testing::Le(OpenTypeSvgGlyphLimits::kMaximumCachedRetainedBytes))
        << "glyph " << glyph;
    EXPECT_THAT(usage.documents, testing::Ge(1u));
  }
  EXPECT_THAT(OpenTypeSvgGlyphCacheUsageForTesting(registry).documents,
              testing::Lt(static_cast<std::size_t>(kGlyphs)));
}

TEST(OpenTypeSvgGlyphRendererTest, DocumentPastItsParsedPayloadBoundIsIneligible) {
  // Each styled square retains about 3.7 KB of parsed payload, so 2,000 of them pass the bound
  // and the parser refuses the later attributes. Every glyph of the document is then ineligible,
  // including one whose own element was parsed before the bound was reached.
  for (const std::size_t extras : {std::size_t{1000}, std::size_t{2000}}) {
    SCOPED_TRACE(testing::Message() << extras << " styled squares");
    SVGDocument document = MakeHostDocument();
    Registry& registry = document.registry();
    FontManager& fontManager = HostFontManager(registry);
    const FontHandle font = LoadSharedDocumentFont(fontManager, 2, SharedGlyphDocument(2, extras));
    ASSERT_THAT(font, testing::Ne(FontHandle()));
    const bool withinBound = extras == 1000;
    EXPECT_THAT(ResolveOpenTypeSvgGlyphDocument(registry, fontManager, font, 1).eligible,
                testing::Eq(withinBound));
    EXPECT_THAT(ResolveOpenTypeSvgGlyphDocument(registry, fontManager, font, 2).eligible,
                testing::Eq(withinBound));
  }
}

TEST(OpenTypeSvgGlyphRendererTest, HostForgetsResolutionsPastTheResolutionBound) {
  constexpr int kBound = static_cast<int>(OpenTypeSvgGlyphLimits::kMaximumCachedResolutions);
  SVGDocument document = MakeHostDocument();
  Registry& registry = document.registry();
  FontManager& fontManager = HostFontManager(registry);
  // No glyph has an element in the document, so each resolution is cheap and keeps no document.
  const FontHandle font = LoadSharedDocumentFont(fontManager, kBound + 1, SharedGlyphDocument(0));
  ASSERT_THAT(font, testing::Ne(FontHandle()));
  for (int glyph = 1; glyph <= kBound; ++glyph) {
    EXPECT_THAT(ResolveOpenTypeSvgGlyphDocument(registry, fontManager, font, glyph).eligible,
                testing::IsFalse());
  }
  EXPECT_THAT(OpenTypeSvgGlyphCacheUsageForTesting(registry).resolutions,
              testing::Eq(static_cast<std::size_t>(kBound)));
  EXPECT_THAT(ResolveOpenTypeSvgGlyphDocument(registry, fontManager, font, kBound + 1).eligible,
              testing::IsFalse());
  const OpenTypeSvgGlyphCacheUsage usage = OpenTypeSvgGlyphCacheUsageForTesting(registry);
  EXPECT_THAT(usage.resolutions, testing::Eq(1u));
  EXPECT_THAT(usage.documents, testing::Eq(0u));
}

TEST(OpenTypeSvgGlyphRendererTest, NestedGlyphDocumentWorkIsRefusedWithoutBeingRemembered) {
  SVGDocument document = MakeHostDocument();
  Registry& registry = document.registry();
  FontManager& fontManager = HostFontManager(registry);
  const FontHandle font = LoadSharedDocumentFont(fontManager, 2, SharedGlyphDocument(2));
  ASSERT_THAT(font, testing::Ne(FontHandle()));
  ASSERT_THAT(ResolveOpenTypeSvgGlyphDocument(registry, fontManager, font, 1).eligible,
              testing::IsTrue());

  std::unique_ptr<RendererInterface> renderer = CreateActiveRendererInstance();
  ASSERT_THAT(renderer, testing::NotNull());
  renderer->beginFrame(RenderViewport{.size = Vector2d(96, 96), .devicePixelRatio = 1.0});
  RunInsideOpenTypeSvgGlyphDocumentForTesting([&] {
    EXPECT_THAT(ResolveOpenTypeSvgGlyphDocument(registry, fontManager, font, 2).eligible,
                testing::IsFalse());
    RendererTextMaterializationBudget budget;
    EXPECT_THAT(PrepareOpenTypeSvgGlyph(*renderer, registry, fontManager, font, 1, 64.0,
                                        Transform2d(), BlackGlyphContext(), budget),
                testing::Eq(std::nullopt));
  });
  RendererTextMaterializationBudget budget;
  EXPECT_THAT(PrepareOpenTypeSvgGlyph(*renderer, registry, fontManager, font, 1, 64.0,
                                      Transform2d(), BlackGlyphContext(), budget),
              testing::Optional(testing::_));
  renderer->endFrame();
  EXPECT_THAT(ResolveOpenTypeSvgGlyphDocument(registry, fontManager, font, 2).eligible,
              testing::IsTrue());
}

}  // namespace
}  // namespace donner::svg
