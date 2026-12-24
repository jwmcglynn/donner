#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <fstream>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "donner/base/tests/BaseTestUtils.h"
#include "donner/base/tests/Runfiles.h"
#include "donner/css/FontFace.h"
#include "donner/svg/components/text/ComputedTextComponent.h"
#include "donner/svg/resources/FontManager.h"
#include "donner/svg/text/TextBackendSimple.h"
#include "donner/svg/text/TextEngine.h"
#include "donner/svg/text/TextLayoutParams.h"
#include "donner/svg/text/tests/TextTierTestUtils.h"

namespace donner::svg {
namespace {

using ::testing::ElementsAre;
using ::testing::SizeIs;

FontHandle LoadFace(FontManager& fontManager, const std::string& filename, const char* family,
                    bool trusted = true) {
  const std::string fontPath =
      Runfiles::instance().Rlocation("third_party/resvg-test-suite/fonts/" + filename);
  std::ifstream file(fontPath, std::ios::binary);
  if (!file) {
    return {};
  }

  file.seekg(0, std::ios::end);
  const auto size = file.tellg();
  file.seekg(0);

  auto fontData = std::make_shared<const std::vector<uint8_t>>(static_cast<size_t>(size));
  file.read(reinterpret_cast<char*>(const_cast<uint8_t*>(fontData->data())), size);

  css::FontFaceSource source;
  source.kind = css::FontFaceSource::Kind::Data;
  source.payload = fontData;
  source.trusted = trusted;

  css::FontFace face;
  face.familyName = RcString(family);
  face.sources.push_back(std::move(source));
  fontManager.addFontFace(face);
  return fontManager.findFont(RcString(family));
}

FontHandle LoadNotoSans(FontManager& fontManager, bool trusted = true) {
  return LoadFace(fontManager, "NotoSans-Regular.ttf", "Noto Sans", trusted);
}

FontHandle LoadRobotoFlex(FontManager& fontManager) {
  return LoadFace(fontManager, "case-scoped/text/font-variation-settings/RobotoFlex.subset.ttf",
                  "Roboto Flex");
}

components::ComputedTextComponent::TextSpan MakeSpan(std::string_view text, bool startsNewChunk) {
  components::ComputedTextComponent::TextSpan span;
  span.text = RcString(text);
  span.start = 0;
  span.end = text.size();
  span.startsNewChunk = startsNewChunk;
  return span;
}

TextLayoutParams MakeParams() {
  TextLayoutParams params;
  params.fontSize = Lengthd(64.0, Lengthd::Unit::Px);
  params.fontFamilies = {RcString("Noto Sans")};
  params.viewBox = Box2d(Vector2d::Zero(), Vector2d(200, 200));
  params.fontMetrics = FontMetrics();
  return params;
}

TEST(TextSpanPositioningTest, SizeAdjustUsesTheSelectedNotoSansFaceMetrics) {
  Registry registry;
  FontManager fontManager(registry);
  auto backend = std::make_unique<TextBackendSimple>(fontManager, registry);
  TextEngine engine(fontManager, registry, std::move(backend));
  const FontHandle font = LoadNotoSans(fontManager);
  ASSERT_THAT(static_cast<bool>(font), testing::IsTrue());
  EXPECT_EQ(engine.fontVMetrics(font).xHeight, 536);
  components::ComputedTextComponent text;
  text.spans.push_back(MakeSpan("Text", true));
  auto params = MakeParams();
  params.fontSizeAdjust = 0.3;
  const auto runs = engine.layout(text, params);
  ASSERT_THAT(runs, ElementsAre(testing::Field(&TextRun::glyphs, SizeIs(4))));
  EXPECT_EQ(runs.front().font, font);
  EXPECT_FLOAT_EQ(runs.front().usedFontSizePx, 64.0f * 0.3f / 0.536f);
}

TEST(TextSpanPositioningTest, SpanPositionLengthsUseTheirRetainedMetrics) {
  Registry registry;
  FontManager fontManager(registry);
  auto backend = std::make_unique<TextBackendSimple>(fontManager, registry);
  TextEngine engine(fontManager, registry, std::move(backend));
  ASSERT_TRUE(static_cast<bool>(LoadNotoSans(fontManager)));

  auto contextual = MakeSpan("A", true);
  FontMetrics contextualMetrics = FontMetrics::DefaultsWithFontSize(25.0);
  contextualMetrics.lhPx = 50.0;
  contextual.fontMetrics = std::make_shared<const FontMetrics>(contextualMetrics);
  contextual.dxList.push_back(Lengthd(1.0, Lengthd::Unit::Em));
  contextual.dyList.push_back(Lengthd(1.0, Lengthd::Unit::Lh));

  auto explicitPixels = MakeSpan("A", true);
  explicitPixels.dxList.push_back(Lengthd(25.0, Lengthd::Unit::Px));
  explicitPixels.dyList.push_back(Lengthd(50.0, Lengthd::Unit::Px));

  components::ComputedTextComponent contextualText;
  contextualText.spans.push_back(std::move(contextual));
  components::ComputedTextComponent explicitText;
  explicitText.spans.push_back(std::move(explicitPixels));
  auto rootParams = MakeParams();
  rootParams.fontMetrics = FontMetrics::DefaultsWithFontSize(64.0);
  rootParams.fontMetrics.lhPx = 30.0;

  const auto contextualRuns = engine.layout(contextualText, rootParams);
  const auto explicitRuns = engine.layout(explicitText, rootParams);
  ASSERT_THAT(contextualRuns, ElementsAre(testing::Field(&TextRun::glyphs, SizeIs(1))));
  ASSERT_THAT(explicitRuns, ElementsAre(testing::Field(&TextRun::glyphs, SizeIs(1))));
  EXPECT_THAT(
      Vector2d(contextualRuns[0].glyphs[0].xPosition, contextualRuns[0].glyphs[0].yPosition),
      Vector2Eq(testing::DoubleEq(explicitRuns[0].glyphs[0].xPosition),
                testing::DoubleEq(explicitRuns[0].glyphs[0].yPosition)));
}

TEST(TextSpanPositioningTest, SimpleBackendFallsBackFromUntrustedDocumentFont) {
  Registry registry;
  FontManager fontManager(registry);
  auto backend = std::make_unique<TextBackendSimple>(fontManager, registry);
  TextEngine engine(fontManager, registry, std::move(backend));

  const FontHandle documentFont = LoadNotoSans(fontManager, false);
  ASSERT_TRUE(static_cast<bool>(documentFont));
  ASSERT_FALSE(fontManager.isTrustedFont(documentFont));

  const FontHandle fallback = fontManager.fallbackFont();
  ASSERT_TRUE(static_cast<bool>(fallback));
  ASSERT_TRUE(fontManager.isTrustedFont(fallback));

  components::ComputedTextComponent text;
  text.spans.push_back(MakeSpan("A", true));

  const auto runs = engine.layout(text, MakeParams());

  ASSERT_THAT(runs, ElementsAre(testing::Field(&TextRun::glyphs, SizeIs(1))));
  EXPECT_EQ(runs[0].font, fallback);
  const TextGlyph& glyph = runs[0].glyphs.front();
  const Path outline = engine.glyphOutline(runs[0].font, glyph.glyphIndex,
                                           engine.scaleForEmToPixels(runs[0].font, 64.0f));
  EXPECT_THAT(outline.commands(), testing::Not(testing::IsEmpty()));
}

// This exact Latin case preserves the e-x kerning result across a paint-only tspan boundary.
TEST(TextSpanPositioningTest, SimpleBackendPaintOnlySplitMatchesUnsplitGlyphPositions) {
  Registry registry;
  FontManager fontManager(registry);
  auto backend = std::make_unique<TextBackendSimple>(fontManager, registry);
  TextEngine engine(fontManager, registry, std::move(backend));
  ASSERT_TRUE(static_cast<bool>(LoadNotoSans(fontManager)));

  components::ComputedTextComponent unsplitText;
  unsplitText.spans.push_back(MakeSpan("Text", true));

  components::ComputedTextComponent splitText;
  splitText.spans.push_back(MakeSpan("Te", true));
  auto trailingSpan = MakeSpan("xt", false);
  trailingSpan.paintOrder.order = {PaintComponent::Stroke, PaintComponent::Fill,
                                   PaintComponent::Markers};
  splitText.spans.push_back(std::move(trailingSpan));

  const auto unsplitRuns = engine.layout(unsplitText, MakeParams());
  const auto splitRuns = engine.layout(splitText, MakeParams());

  ASSERT_THAT(unsplitRuns, ElementsAre(testing::Field(&TextRun::glyphs, SizeIs(4))));
  ASSERT_THAT(splitRuns, ElementsAre(testing::Field(&TextRun::glyphs, SizeIs(2)),
                                     testing::Field(&TextRun::glyphs, SizeIs(2))));
  const auto splitGlyphAt = [&splitRuns](size_t index) -> const TextGlyph& {
    return index < 2 ? splitRuns[0].glyphs[index] : splitRuns[1].glyphs[index - 2];
  };
  for (size_t glyphIndex = 0; glyphIndex < 4; ++glyphIndex) {
    const TextGlyph& unsplitGlyph = unsplitRuns[0].glyphs[glyphIndex];
    const TextGlyph& splitGlyph = splitGlyphAt(glyphIndex);
    const Path unsplitOutline =
        engine.glyphOutline(unsplitRuns[0].font, unsplitGlyph.glyphIndex,
                            engine.scaleForEmToPixels(unsplitRuns[0].font, 64.0f));
    const Path splitOutline = engine.glyphOutline(
        splitRuns[glyphIndex < 2 ? 0 : 1].font, splitGlyph.glyphIndex,
        engine.scaleForEmToPixels(splitRuns[glyphIndex < 2 ? 0 : 1].font, 64.0f));
    ASSERT_THAT(unsplitOutline.commands(), testing::Not(testing::IsEmpty()));
    ASSERT_THAT(splitOutline.commands(), testing::Not(testing::IsEmpty()));
    const Box2d unsplitBounds = unsplitOutline.transformedBounds(
        Transform2d::Translate(Vector2d(unsplitGlyph.xPosition, unsplitGlyph.yPosition)));
    const Box2d splitBounds = splitOutline.transformedBounds(
        Transform2d::Translate(Vector2d(splitGlyph.xPosition, splitGlyph.yPosition)));

    EXPECT_EQ(splitGlyph.glyphIndex, unsplitGlyph.glyphIndex) << glyphIndex;
    EXPECT_DOUBLE_EQ(splitGlyph.xPosition, unsplitGlyph.xPosition) << glyphIndex;
    EXPECT_DOUBLE_EQ(splitGlyph.yPosition, unsplitGlyph.yPosition) << glyphIndex;
    EXPECT_DOUBLE_EQ(splitGlyph.yAdvance, unsplitGlyph.yAdvance) << glyphIndex;
    // Compare the placed advance so cross-span kerning has the same meaning regardless of
    // whether the backend folds it into xAdvance or applies it at the next glyph position.
    const double unsplitAdvance =
        glyphIndex + 1 < 4
            ? unsplitRuns[0].glyphs[glyphIndex + 1].xPosition - unsplitGlyph.xPosition
            : unsplitGlyph.xAdvance;
    const double splitAdvance = glyphIndex + 1 < 4
                                    ? splitGlyphAt(glyphIndex + 1).xPosition - splitGlyph.xPosition
                                    : splitGlyph.xAdvance;
    EXPECT_DOUBLE_EQ(splitAdvance, unsplitAdvance) << glyphIndex;
    EXPECT_THAT(splitBounds,
                BoxEq(Vector2Eq(testing::DoubleNear(unsplitBounds.topLeft.x, 1e-9),
                                testing::DoubleNear(unsplitBounds.topLeft.y, 1e-9)),
                      Vector2Eq(testing::DoubleNear(unsplitBounds.bottomRight.x, 1e-9),
                                testing::DoubleNear(unsplitBounds.bottomRight.y, 1e-9))))
        << glyphIndex;
  }
}

/// Holds the font-backed engine and an observer valid for the engine's lifetime.
struct TextPathPairFixture {
  Registry registry;
  FontManager fonts{registry};
  TextBackendSimple* backend = nullptr;
  std::unique_ptr<TextEngine> engine;
  FontHandle font;

  TextPathPairFixture() {
    auto ownedBackend = std::make_unique<TextBackendSimple>(fonts, registry);
    backend = ownedBackend.get();
    engine = std::make_unique<TextEngine>(fonts, registry, std::move(ownedBackend));
    font = LoadNotoSans(fonts);
  }
};

components::ComputedTextComponent::TextSpan MakeStraightPathSpan(std::string_view text,
                                                                 bool startsNewChunk,
                                                                 Entity source = Entity{1},
                                                                 double startX = 0.0) {
  auto span = MakeSpan(text, startsNewChunk);
  span.pathSpline =
      PathBuilder().moveTo(Vector2d(startX, 0.0)).lineTo(Vector2d(startX + 400.0, 0.0)).build();
  span.textPathSourceEntity = source;
  return span;
}

/// Derive straight-baseline origins from the font backend's independent whole-run metrics.
std::vector<double> StraightPathOrigins(const TextBackend::ShapedRun& shaped, double startX = 0.0) {
  std::vector<double> result;
  double advance = startX;
  for (const auto& glyph : shaped.glyphs) {
    advance += glyph.xKern;
    result.push_back(advance + glyph.xOffset);
    advance += glyph.xAdvance;
  }
  return result;
}

std::vector<TextGlyph> PathGlyphs(const std::vector<TextRun>& runs) {
  std::vector<TextGlyph> glyphs;
  for (const auto& run : runs) {
    glyphs.insert(glyphs.end(), run.glyphs.begin(), run.glyphs.end());
  }
  return glyphs;
}

TEST(TextSpanPositioningTest, SimpleBackendTextPathSplitPreservesPairKerning) {
  TextPathPairFixture fixture;
  ASSERT_TRUE(static_cast<bool>(fixture.font));
  const auto shaped = fixture.backend->shapeRun(fixture.font, 64.0f, "Text", 0, 4, false,
                                                FontVariant::Normal, false);
  ASSERT_THAT(shaped.glyphs, SizeIs(4));
  const double boundaryKern =
      fixture.backend->crossSpanKern(fixture.font, 64.0f, fixture.font, 64.0f, U'e', U'x', false);
  ASSERT_NE(boundaryKern, 0.0) << "The font pair must exercise an actual kerning adjustment";
  EXPECT_DOUBLE_EQ(shaped.glyphs[2].xKern, boundaryKern);
  const auto expected = StraightPathOrigins(shaped);

  components::ComputedTextComponent unsplit;
  unsplit.spans.push_back(MakeStraightPathSpan("Text", true));
  components::ComputedTextComponent split;
  split.spans.push_back(MakeStraightPathSpan("Te", true));
  auto tail = MakeStraightPathSpan("xt", false);
  tail.paintOrder.order = {PaintComponent::Stroke, PaintComponent::Fill, PaintComponent::Markers};
  split.spans.push_back(std::move(tail));
  const auto wholeGlyphs = PathGlyphs(fixture.engine->layout(unsplit, MakeParams()));
  const auto splitGlyphs = PathGlyphs(fixture.engine->layout(split, MakeParams()));
  ASSERT_THAT(wholeGlyphs, SizeIs(4));
  ASSERT_THAT(splitGlyphs, SizeIs(4));
  for (size_t i = 0; i < shaped.glyphs.size(); ++i) {
    SCOPED_TRACE(i);
    EXPECT_EQ(wholeGlyphs[i].glyphIndex, shaped.glyphs[i].glyphIndex);
    EXPECT_EQ(splitGlyphs[i].glyphIndex, shaped.glyphs[i].glyphIndex);
    EXPECT_DOUBLE_EQ(wholeGlyphs[i].xPosition, expected[i]);
    EXPECT_DOUBLE_EQ(splitGlyphs[i].xPosition, expected[i]);
    EXPECT_DOUBLE_EQ(splitGlyphs[i].yPosition, shaped.glyphs[i].yOffset);
    EXPECT_DOUBLE_EQ(splitGlyphs[i].xAdvance, shaped.glyphs[i].xAdvance);
    EXPECT_DOUBLE_EQ(splitGlyphs[i].rotateDegrees, 0.0);
  }
}

TEST(TextSpanPositioningTest, SimpleBackendTextPathYOnlySplitPreservesPairKerning) {
  TextPathPairFixture fixture;
  ASSERT_TRUE(static_cast<bool>(fixture.font));
  const auto shaped = fixture.backend->shapeRun(fixture.font, 64.0f, "Text", 0, 4, false,
                                                FontVariant::Normal, false);
  ASSERT_THAT(shaped.glyphs, SizeIs(4));
  ASSERT_NE(
      fixture.backend->crossSpanKern(fixture.font, 64.0f, fixture.font, 64.0f, U'e', U'x', false),
      0.0);
  const auto expected = StraightPathOrigins(shaped);
  components::ComputedTextComponent text;
  text.spans.push_back(MakeStraightPathSpan("Te", true));
  auto tail = MakeStraightPathSpan("xt", true);
  tail.yList = {Lengthd(20.0, Lengthd::Unit::Px), Lengthd(40.0, Lengthd::Unit::Px)};
  ASSERT_THAT(tail.xList, testing::IsEmpty());
  text.spans.push_back(std::move(tail));
  const auto glyphs = PathGlyphs(fixture.engine->layout(text, MakeParams()));
  ASSERT_THAT(glyphs, SizeIs(4));
  for (size_t i = 0; i < shaped.glyphs.size(); ++i) {
    SCOPED_TRACE(i);
    EXPECT_EQ(glyphs[i].glyphIndex, shaped.glyphs[i].glyphIndex);
    EXPECT_DOUBLE_EQ(glyphs[i].xPosition, expected[i]);
    EXPECT_DOUBLE_EQ(glyphs[i].yPosition, shaped.glyphs[i].yOffset);
    EXPECT_DOUBLE_EQ(glyphs[i].xAdvance, shaped.glyphs[i].xAdvance);
  }
}

TEST(TextSpanPositioningTest, SimpleBackendTextPathEmptySpanPreservesPairKerning) {
  TextPathPairFixture fixture;
  ASSERT_TRUE(static_cast<bool>(fixture.font));
  const auto shaped = fixture.backend->shapeRun(fixture.font, 64.0f, "Text", 0, 4, false,
                                                FontVariant::Normal, false);
  ASSERT_THAT(shaped.glyphs, SizeIs(4));
  ASSERT_NE(
      fixture.backend->crossSpanKern(fixture.font, 64.0f, fixture.font, 64.0f, U'e', U'x', false),
      0.0);
  const auto expected = StraightPathOrigins(shaped);
  components::ComputedTextComponent text;
  text.spans.push_back(MakeStraightPathSpan("Te", true));
  text.spans.push_back(MakeStraightPathSpan("", false));
  text.spans.push_back(MakeStraightPathSpan("xt", false));
  const auto runs = fixture.engine->layout(text, MakeParams());
  ASSERT_THAT(runs, SizeIs(3));
  EXPECT_THAT(runs[1].glyphs, SizeIs(0));
  const auto glyphs = PathGlyphs(runs);
  ASSERT_THAT(glyphs, SizeIs(4));
  for (size_t i = 0; i < shaped.glyphs.size(); ++i) {
    SCOPED_TRACE(i);
    EXPECT_EQ(glyphs[i].glyphIndex, shaped.glyphs[i].glyphIndex);
    EXPECT_DOUBLE_EQ(glyphs[i].xPosition, expected[i]);
    EXPECT_DOUBLE_EQ(glyphs[i].xAdvance, shaped.glyphs[i].xAdvance);
  }
}

TEST(TextSpanPositioningTest, SimpleBackendTextPathNoKerningKeepsSplitAndUnsplitEqual) {
  TextPathPairFixture fixture;
  ASSERT_TRUE(static_cast<bool>(fixture.font));
  const auto shaped = fixture.backend->shapeRunNoKerning(fixture.font, 64.0f, "Text", 0, 4, false,
                                                         FontVariant::Normal, false);
  ASSERT_THAT(shaped.glyphs, SizeIs(4));
  const auto expected = StraightPathOrigins(shaped);
  components::ComputedTextComponent whole;
  whole.spans.push_back(MakeStraightPathSpan("Text", true));
  components::ComputedTextComponent split;
  split.spans.push_back(MakeStraightPathSpan("Te", true));
  split.spans.push_back(MakeStraightPathSpan("xt", false));
  auto params = MakeParams();
  params.fontKerning = FontKerning::None;
  const auto wholeGlyphs = PathGlyphs(fixture.engine->layout(whole, params));
  const auto splitGlyphs = PathGlyphs(fixture.engine->layout(split, params));
  ASSERT_THAT(wholeGlyphs, SizeIs(4));
  ASSERT_THAT(splitGlyphs, SizeIs(4));
  for (size_t i = 0; i < expected.size(); ++i) {
    SCOPED_TRACE(i);
    EXPECT_DOUBLE_EQ(wholeGlyphs[i].xPosition, expected[i]);
    EXPECT_DOUBLE_EQ(splitGlyphs[i].xPosition, expected[i]);
    EXPECT_DOUBLE_EQ(splitGlyphs[i].xAdvance, shaped.glyphs[i].xAdvance);
  }
}

TEST(TextSpanPositioningTest, SimpleBackendTextPathNewPathStartsWithoutPriorPairKerning) {
  TextPathPairFixture fixture;
  ASSERT_TRUE(static_cast<bool>(fixture.font));
  const auto shaped =
      fixture.backend->shapeRun(fixture.font, 64.0f, "xt", 0, 2, false, FontVariant::Normal, false);
  ASSERT_THAT(shaped.glyphs, SizeIs(2));
  const auto expected = StraightPathOrigins(shaped, 100.0);
  components::ComputedTextComponent text;
  text.spans.push_back(MakeStraightPathSpan("Te", true, Entity{1}));
  text.spans.push_back(MakeStraightPathSpan("xt", false, Entity{2}, 100.0));
  const auto runs = fixture.engine->layout(text, MakeParams());
  ASSERT_THAT(runs, SizeIs(2));
  ASSERT_THAT(runs[1].glyphs, SizeIs(2));
  for (size_t i = 0; i < expected.size(); ++i) {
    SCOPED_TRACE(i);
    EXPECT_EQ(runs[1].glyphs[i].glyphIndex, shaped.glyphs[i].glyphIndex);
    EXPECT_DOUBLE_EQ(runs[1].glyphs[i].xPosition, expected[i]);
    EXPECT_DOUBLE_EQ(runs[1].glyphs[i].xAdvance, shaped.glyphs[i].xAdvance);
  }
}

TEST(TextSpanPositioningTest, ManyBidiContextsShareVariableGlyphMeasurements) {
  DONNER_SKIP_UNLESS_TEXT_BUILT_IN();
  Registry registry;
  FontManager fontManager(registry);
  TextEngine engine(fontManager, registry,
                    std::make_unique<TextBackendSimple>(fontManager, registry));
  ASSERT_THAT(static_cast<bool>(LoadRobotoFlex(fontManager)), testing::IsTrue());
  constexpr std::size_t kContexts = 40;
  std::string content;
  for (std::size_t context = 0; context < kContexts; ++context) {
    content += "abcdefghiklmnor \xD7\x90 ";
  }
  components::ComputedTextComponent text;
  text.spans.push_back(MakeSpan(content, true));
  auto params = MakeParams();
  params.fontFamilies = {RcString("Roboto Flex")};
  // Fifteen Latin letters, one Hebrew letter and two spaces per context.
  EXPECT_THAT(engine.layout(text, params),
              ElementsAre(testing::Field(&TextRun::glyphs, SizeIs(kContexts * 18))));
}

TEST(TextSpanPositioningTest, SeparateChunksShareOneVariationAllowance) {
  Registry registry;
  FontManager fontManager(registry);
  auto backend = std::make_unique<TextBackendSimple>(fontManager, registry);
  const TextBackendSimple& measure = *backend;
  TextEngine engine(fontManager, registry, std::move(backend));
  const FontHandle font = LoadRobotoFlex(fontManager);
  ASSERT_THAT(static_cast<bool>(font), testing::IsTrue());

  constexpr std::string_view kText = "abcdefghiklmnor";
  constexpr std::uint32_t kWeight = 0x77676874u;
  // Each span asks for its own weight, so no measurement can be shared.
  const auto weight = [](std::size_t span) { return 401.0 + static_cast<double>(span) * 0.125; };
  const auto layoutGlyphs = [&](std::size_t spans) {
    components::ComputedTextComponent text;
    for (std::size_t index = 0; index < spans; ++index) {
      auto span = MakeSpan(kText, true);
      EXPECT_THAT(span.fontVariationSettings.set(kWeight, weight(index)), testing::IsTrue());
      text.spans.push_back(std::move(span));
    }
    auto params = MakeParams();
    params.fontFamilies = {RcString("Roboto Flex")};
    std::size_t glyphs = 0;
    for (const TextRun& run : engine.layout(text, params)) {
      glyphs += run.glyphs.size();
    }
    return glyphs;
  };

  components::ComputedTextComponent single;
  single.spans.push_back(MakeSpan(kText, true));
  ASSERT_THAT(single.spans[0].fontVariationSettings.set(kWeight, weight(0)), testing::IsTrue());
  auto params = MakeParams();
  params.fontFamilies = {RcString("Roboto Flex")};
  const auto runs = engine.layout(single, params);
  ASSERT_THAT(runs, ElementsAre(testing::Field(&TextRun::glyphs, SizeIs(kText.size()))));
  std::size_t spanWork = 0;
  for (const TextGlyph& glyph : runs[0].glyphs) {
    const auto complexity = measure.variableGlyphOutlineComplexity(font, glyph.glyphIndex,
                                                                   runs[0].fontVariationSettings);
    ASSERT_THAT(complexity, testing::Optional(testing::_));
    spanWork += complexity->work;
  }
  constexpr std::size_t kSpans = 4;
  engine.setVariationWorkLimitForTesting(kSpans * spanWork);
  EXPECT_THAT(layoutGlyphs(kSpans), testing::Eq(kSpans * kText.size()));
  EXPECT_THAT(layoutGlyphs(kSpans + 1), testing::Eq(0u));
  // Each layout starts with the whole allowance again.
  EXPECT_THAT(layoutGlyphs(kSpans), testing::Eq(kSpans * kText.size()));
  engine.setVariationWorkLimitForTesting(kSpans * spanWork - 1);
  EXPECT_THAT(layoutGlyphs(kSpans), testing::Eq(0u));
}

FontVariationSettings WidthSettings(double width) {
  FontVariationSettings settings;
  EXPECT_THAT(settings.set(0x77647468u, width), testing::IsTrue());
  return settings;
}

TEST(TextSpanPositioningTest, FaceUnitsOverTheVariationAllowanceUseTheDefaultInstance) {
  Registry registry;
  FontManager fontManager(registry);
  const FontHandle font = LoadRobotoFlex(fontManager);
  ASSERT_THAT(static_cast<bool>(font), testing::IsTrue());
  const auto ch = [&](double width, std::optional<std::size_t> limit) {
    TextEngine engine(fontManager, registry,
                      std::make_unique<TextBackendSimple>(fontManager, registry));
    if (limit) {
      engine.setVariationWorkLimitForTesting(*limit);
    }
    return engine
        .cachedFaceUnits(font, 40.0f, 40.0, false, TextOrientation::Mixed, WidthSettings(width))
        .chInEm;
  };
  const double defaultAdvance = ch(100.0, std::nullopt);
  EXPECT_THAT(ch(151.0, std::nullopt), testing::Gt(defaultAdvance));
  EXPECT_THAT(ch(151.0, 1), testing::DoubleEq(defaultAdvance));
}

TEST(TextSpanPositioningTest, FaceUnitCacheStaysBoundedForManyInstances) {
  Registry registry;
  FontManager fontManager(registry);
  TextEngine engine(fontManager, registry,
                    std::make_unique<TextBackendSimple>(fontManager, registry));
  const FontHandle font = LoadRobotoFlex(fontManager);
  ASSERT_THAT(static_cast<bool>(font), testing::IsTrue());
  const auto measure = [&](double width) {
    return engine
        .cachedFaceUnits(font, 40.0f, 40.0, false, TextOrientation::Mixed, WidthSettings(width))
        .chInEm;
  };
  const double narrow = measure(25.0);
  EXPECT_THAT(engine.cachedFaceUnitsCountForTesting(), testing::Eq(1u));
  EXPECT_THAT(measure(151.0), testing::Gt(narrow));
  EXPECT_THAT(engine.cachedFaceUnitsCountForTesting(), testing::Eq(2u));
  // The axis ends at 151, so this is the same instance.
  EXPECT_THAT(measure(200.0), testing::Eq(measure(151.0)));
  EXPECT_THAT(engine.cachedFaceUnitsCountForTesting(), testing::Eq(2u));

  std::size_t largest = 0;
  for (std::size_t index = 0; index < TextEngine::kMaximumCachedFaceUnits + 8; ++index) {
    // A size of zero adds an entry without shaping, which keeps the loop short.
    (void)engine.cachedFaceUnits(font, 0.0f, 0.0, false, TextOrientation::Mixed,
                                 WidthSettings(26.0 + static_cast<double>(index) * 0.0625));
    largest = std::max(largest, engine.cachedFaceUnitsCountForTesting());
  }
  EXPECT_THAT(largest, testing::Eq(TextEngine::kMaximumCachedFaceUnits));
  EXPECT_THAT(measure(25.0), testing::Eq(narrow));
}

}  // namespace
}  // namespace donner::svg
