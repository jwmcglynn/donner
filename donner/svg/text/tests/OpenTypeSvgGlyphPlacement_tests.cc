#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <cstdint>
#include <fstream>
#include <iterator>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "donner/base/EcsRegistry.h"
#include "donner/base/Length.h"
#include "donner/base/tests/Runfiles.h"
#include "donner/css/FontFace.h"
#include "donner/svg/components/text/ComputedTextComponent.h"
#include "donner/svg/resources/FontManager.h"
#include "donner/svg/text/OpenTypeSvgGlyph.h"
#include "donner/svg/text/TextBackendSimple.h"
#include "donner/svg/text/TextEngine.h"
#include "donner/svg/text/TextLayoutParams.h"

namespace donner::svg {
namespace {

std::shared_ptr<const std::vector<std::uint8_t>> LoadSvgGlyphFont() {
  const std::string filename = Runfiles::instance().Rlocation(
      "third_party/resvg-test-suite/fonts/case-scoped/text/color-font/svg-font/"
      "TwitterColorEmoji.subset.ttf");
  std::ifstream input(filename, std::ios::binary);
  return std::make_shared<const std::vector<std::uint8_t>>(std::istreambuf_iterator<char>(input),
                                                           std::istreambuf_iterator<char>());
}

FontHandle RegisterSvgGlyphFont(FontManager& manager) {
  css::FontFaceSource source;
  source.kind = css::FontFaceSource::Kind::Data;
  source.payload = LoadSvgGlyphFont();
  source.trusted = true;
  css::FontFace face;
  face.familyName = RcString("Twitter Color Emoji");
  face.sources.push_back(std::move(source));
  manager.addFontFace(face);
  return manager.findFont(face.familyName);
}

components::ComputedTextComponent::TextSpan Span(std::string_view text) {
  components::ComputedTextComponent::TextSpan span{};
  span.text = RcString(text);
  span.start = 0;
  span.end = text.size();
  span.startsNewChunk = true;
  return span;
}

TextLayoutParams Params(double fontSize) {
  TextLayoutParams params;
  params.fontFamilies = {RcString("Twitter Color Emoji")};
  params.fontSize = Lengthd(fontSize, Lengthd::Unit::Px);
  params.viewBox = Box2d(Vector2d::Zero(), Vector2d(200, 200));
  return params;
}

TEST(OpenTypeSvgGlyphPlacementTest, CoordinateListPositionsJoinedGlyphAtFirstAddressableCharacter) {
  Registry registry;
  FontManager manager(registry);
  ASSERT_THAT(RegisterSvgGlyphFont(manager), testing::Ne(FontHandle()));
  TextEngine engine(manager, registry, std::make_unique<TextBackendSimple>(manager, registry));

  components::ComputedTextComponent text;
  auto span = Span("😁🦀🏳️\u200D🌈");
  span.xList = {Lengthd(52)};
  span.yList = {Lengthd(90), Lengthd(111), Lengthd(130), Lengthd(150)};
  text.spans.push_back(std::move(span));
  const std::vector<TextRun> runs = engine.layout(text, Params(32));

  ASSERT_THAT(runs, testing::SizeIs(1));
  ASSERT_THAT(runs[0].glyphs, testing::SizeIs(3));
  EXPECT_THAT(runs[0].glyphs[0].yPosition, testing::DoubleNear(90.0, 1e-6));
  EXPECT_THAT(runs[0].glyphs[1].yPosition, testing::DoubleNear(111.0, 1e-6));
  EXPECT_THAT(runs[0].glyphs[2].yPosition, testing::DoubleNear(130.0, 1e-6));
  EXPECT_THAT(runs[0].glyphs[2].glyphIndex, testing::Eq(11));
  EXPECT_THAT(QueryOpenTypeSvgGlyph(manager, runs[0].font, 11), testing::Optional(testing::_));
}

TEST(OpenTypeSvgGlyphPlacementTest, BackwardRunReversesGraphemesButKeepsTheLogicalFlagCluster) {
  Registry registry;
  FontManager manager(registry);
  const FontHandle font = RegisterSvgGlyphFont(manager);
  ASSERT_THAT(font, testing::Ne(FontHandle()));
  TextBackendSimple backend(manager, registry);
  TextBackend::ShapingContext context;
  context.rightToLeft = true;
  constexpr std::string_view kText = "X😀🏳️\u200D🌈😃Y";
  const auto shaped =
      backend.shapeRunInContext(font, 32.0f, kText, context, 1, kText.size() - 2, false,
                                TextOrientation::Mixed, FontVariant::Normal, /*kerning=*/true);
  EXPECT_THAT(shaped.backward, testing::Optional(testing::IsTrue()));
  ASSERT_THAT(shaped.glyphs, testing::SizeIs(3));
  EXPECT_THAT(shaped.glyphs[0].glyphIndex, testing::Eq(7));
  EXPECT_THAT(shaped.glyphs[0].cluster, testing::Eq(kText.find("😃")));
  EXPECT_THAT(shaped.glyphs[1].glyphIndex, testing::Eq(11));
  EXPECT_THAT(shaped.glyphs[1].cluster, testing::Eq(kText.find("🏳")));
  EXPECT_THAT(shaped.glyphs[1].xAdvance, testing::DoubleNear(32.0, 1e-6));
  EXPECT_THAT(shaped.glyphs[2].glyphIndex, testing::Eq(5));
  EXPECT_THAT(shaped.glyphs[2].cluster, testing::Eq(1u));
}

TEST(OpenTypeSvgGlyphPlacementTest, RightToLeftFlagUsesTheFirstLogicalYCoordinate) {
  Registry registry;
  FontManager manager(registry);
  ASSERT_THAT(RegisterSvgGlyphFont(manager), testing::Ne(FontHandle()));
  TextEngine engine(manager, registry, std::make_unique<TextBackendSimple>(manager, registry));

  components::ComputedTextComponent text;
  auto span = Span("🏳️\u200D🌈");
  span.rightToLeftInline = true;
  span.xList = {Lengthd(150)};
  span.yList = {Lengthd(40), Lengthd(60), Lengthd(80), Lengthd(100)};
  text.spans.push_back(std::move(span));
  auto params = Params(32);
  params.direction = Direction::Rtl;
  params.bidiOverride = true;
  const auto runs = engine.layout(text, params);

  ASSERT_THAT(runs, testing::SizeIs(1));
  ASSERT_THAT(runs[0].glyphs, testing::SizeIs(1));
  EXPECT_THAT(runs[0].glyphs[0].glyphIndex, testing::Eq(11));
  EXPECT_THAT(runs[0].glyphs[0].yPosition, testing::DoubleNear(40.0, 1e-6));
}

TEST(OpenTypeSvgGlyphPlacementTest, VerticalFallbackHangsFromTheTypographicAscenderTheFaceSelects) {
  Registry registry;
  FontManager manager(registry);
  const FontHandle font = RegisterSvgGlyphFont(manager);
  ASSERT_THAT(font, testing::Ne(FontHandle()));
  TextBackendSimple backend(manager, registry);
  constexpr std::string_view kText = "😁😁";
  const auto shaped = backend.shapeRun(font, 20.0f, kText, 0, kText.size(), true,
                                       TextOrientation::Mixed, FontVariant::Normal, false);

  ASSERT_THAT(shaped.glyphs, testing::SizeIs(2));
  // The face sets USE_TYPO_METRICS: its typographic ascender is 1638 and its horizontal header
  // ascender is 1964, in a 2048-unit em.
  ASSERT_THAT(backend.fontVMetrics(font).ascent, testing::Eq(1964));
  const double expectedOrigin = 1638.0 * backend.scaleForPixelHeight(font, 20.0f);
  EXPECT_THAT(shaped.glyphs,
              testing::Each(testing::Field("yOffset", &TextBackend::ShapedGlyph::yOffset,
                                           testing::DoubleNear(expectedOrigin, 1e-6))));
  EXPECT_THAT(
      shaped.glyphs,
      testing::Each(testing::Field(
          "glyphIndex", &TextBackend::ShapedGlyph::glyphIndex,
          testing::ResultOf(
              "has an SVG alternate",
              [&](int glyph) { return QueryOpenTypeSvgGlyph(manager, font, glyph).has_value(); },
              testing::IsTrue()))));
}

TEST(OpenTypeSvgGlyphPlacementTest, RightToLeftShapingRetainsBothSvgColorGlyphs) {
  Registry registry;
  FontManager manager(registry);
  const FontHandle font = RegisterSvgGlyphFont(manager);
  ASSERT_THAT(font, testing::Ne(FontHandle()));
  TextBackendSimple backend(manager, registry);
  TextBackend::ShapingContext context;
  context.rightToLeft = true;
  constexpr std::string_view kText = "😀😃";
  const auto shaped =
      backend.shapeRunInContext(font, 14.0f, kText, context, 0, kText.size(), false,
                                TextOrientation::Mixed, FontVariant::Normal, /*kerning=*/true);

  ASSERT_THAT(shaped.glyphs, testing::SizeIs(2));
  EXPECT_THAT(
      shaped.glyphs,
      testing::ElementsAre(
          testing::Field("glyphIndex", &TextBackend::ShapedGlyph::glyphIndex, testing::Eq(7)),
          testing::Field("glyphIndex", &TextBackend::ShapedGlyph::glyphIndex, testing::Eq(5))));
  for (const auto& glyph : shaped.glyphs) {
    EXPECT_THAT(QueryOpenTypeSvgGlyph(manager, font, glyph.glyphIndex),
                testing::Optional(testing::_));
  }
}

}  // namespace
}  // namespace donner::svg
