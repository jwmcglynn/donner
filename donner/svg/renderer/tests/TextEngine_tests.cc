#include "donner/svg/text/TextEngine.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <fstream>
#include <iomanip>
#include <iterator>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <sstream>
#include <tuple>
#include <utility>
#include <vector>

#include "donner/base/MathUtils.h"
#include "donner/base/Utf8.h"
#include "donner/base/tests/BaseTestUtils.h"
#include "donner/base/tests/OptionalTestUtils.h"
#include "donner/base/tests/ParseResultTestUtils.h"
#include "donner/base/tests/Runfiles.h"
#include "donner/base/xml/components/TreeComponent.h"
#include "donner/css/FontFace.h"
#include "donner/svg/SVG.h"
#include "donner/svg/components/DocumentResourceFamilyBudget.h"
#include "donner/svg/components/text/ComputedTextGeometryComponent.h"
#include "donner/svg/components/text/TextRootComponent.h"
#include "donner/svg/core/FontMetricsProvider.h"
#include "donner/svg/text/TextBackendFull.h"
#include "donner/svg/text/TextBackendSimple.h"
#include "donner/svg/text/TextEngineHelpers.h"
#include "donner/svg/text/TextLayoutParams.h"
#include "donner/svg/text/tests/TextTierTestUtils.h"

namespace donner::svg {

namespace {

using ::testing::_;
using ::testing::AllOf;
using ::testing::DoubleEq;
using ::testing::DoubleNear;
using ::testing::Each;
using ::testing::ElementsAre;
using ::testing::Eq;
using ::testing::Field;
using ::testing::FloatEq;
using ::testing::Gt;
using ::testing::IsEmpty;
using ::testing::Lt;
using ::testing::Not;
using ::testing::SizeIs;

components::ComputedTextComponent::TextSpan MakeSpan(const std::string& str) {
  components::ComputedTextComponent::TextSpan span;
  span.text = RcString(str);
  span.start = 0;
  span.end = str.size();
  span.startsNewChunk = true;
  return span;
}

TextLayoutParams MakeTextParams(double fontSize) {
  TextLayoutParams params;
  params.fontSize = Lengthd(fontSize, Lengthd::Unit::Px);
  params.viewBox = Box2d(Vector2d::Zero(), Vector2d(200, 200));
  params.fontMetrics = FontMetrics();
  return params;
}

FontHandle LoadResvgFont(FontManager& fontManager, const std::string& fontFilename,
                         const std::string& familyName) {
  const std::string fontsDir = Runfiles::instance().Rlocation("third_party/resvg-test-suite/fonts");
  const std::string fontPath = fontsDir + "/" + fontFilename;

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
  source.trusted = true;

  css::FontFace face;
  face.familyName = RcString(familyName);
  face.sources.push_back(std::move(source));

  fontManager.addFontFace(face);
  return fontManager.findFont(RcString(familyName));
}

auto GlyphIndexIs(auto matcher) {
  return Field("glyphIndex", &TextGlyph::glyphIndex, matcher);
}

auto GlyphXPositionIs(auto matcher) {
  return Field("xPosition", &TextGlyph::xPosition, matcher);
}

auto GlyphYPositionIs(auto matcher) {
  return Field("yPosition", &TextGlyph::yPosition, matcher);
}

auto GlyphXAdvanceIs(auto matcher) {
  return Field("xAdvance", &TextGlyph::xAdvance, matcher);
}

auto GlyphYAdvanceIs(auto matcher) {
  return Field("yAdvance", &TextGlyph::yAdvance, matcher);
}

auto GlyphRotateDegreesIs(auto matcher) {
  return Field("rotateDegrees", &TextGlyph::rotateDegrees, matcher);
}

auto GlyphStretchScaleXIs(auto matcher) {
  return Field("stretchScaleX", &TextGlyph::stretchScaleX, matcher);
}

auto GlyphStretchScaleYIs(auto matcher) {
  return Field("stretchScaleY", &TextGlyph::stretchScaleY, matcher);
}

auto RunFontIs(auto matcher) {
  return Field("font", &TextRun::font, matcher);
}

auto RunGlyphsAre(auto matcher) {
  return Field("glyphs", &TextRun::glyphs, matcher);
}

auto ChunkRangeIs(std::size_t byteStart, std::size_t byteEnd) {
  return AllOf(Field("byteStart", &text_engine_detail::ChunkRange::byteStart, byteStart),
               Field("byteEnd", &text_engine_detail::ChunkRange::byteEnd, byteEnd));
}

auto ChunkTextAnchorIs(TextAnchor textAnchor) {
  return Field("textAnchor", &text_engine_detail::ChunkBoundary::textAnchor, textAnchor);
}

MATCHER_P(FirstGlyphMatches, glyphMatcher, "first glyph matches") {
  if (arg.empty()) {
    *result_listener << "glyph list is empty";
    return false;
  }

  return testing::ExplainMatchResult(glyphMatcher, arg.front(), result_listener);
}

class FakeTextBackend : public TextBackend {
public:
  std::optional<SubSuperMetrics> subSuperMetricsResult;

  FontVMetrics fontVMetrics(FontHandle /*font*/) const override { return {}; }

  float scaleForPixelHeight(FontHandle /*font*/, float pixelHeight) const override {
    return pixelHeight / 1000.0f;
  }

  float scaleForEmToPixels(FontHandle /*font*/, float pixelHeight) const override {
    return pixelHeight / 1000.0f;
  }

  std::optional<UnderlineMetrics> underlineMetrics(FontHandle /*font*/) const override {
    return std::nullopt;
  }

  std::optional<UnderlineMetrics> strikeoutMetrics(FontHandle /*font*/) const override {
    return std::nullopt;
  }

  std::optional<SubSuperMetrics> subSuperMetrics(FontHandle /*font*/) const override {
    return subSuperMetricsResult;
  }

  Path glyphOutline(FontHandle /*font*/, int /*glyphIndex*/, float /*scale*/) const override {
    return Path();
  }

  bool isBitmapOnly(FontHandle /*font*/) const override { return false; }

  bool isCursive(uint32_t /*codepoint*/) const override { return false; }

  bool hasSmallCapsFeature(FontHandle /*font*/) const override { return false; }

  std::optional<BitmapGlyph> bitmapGlyph(FontHandle /*font*/, int /*glyphIndex*/,
                                         float /*scale*/) const override {
    return std::nullopt;
  }

  ShapedRun shapeRun(FontHandle /*font*/, float /*fontSizePx*/, std::string_view /*spanText*/,
                     size_t /*byteOffset*/, size_t /*byteLength*/, bool /*isVertical*/,
                     FontVariant /*fontVariant*/, bool /*forceLogicalOrder*/) const override {
    return {};
  }

  double crossSpanKern(FontHandle /*prevFont*/, float /*prevSizePx*/, FontHandle /*curFont*/,
                       float /*curSizePx*/, uint32_t /*prevCodepoint*/, uint32_t /*curCodepoint*/,
                       bool /*isVertical*/) const override {
    return 0.0;
  }
};

class ScriptedTextBackend : public TextBackend {
public:
  bool reverseClusters = false;

  FontVMetrics fontVMetrics(FontHandle /*font*/) const override {
    return FontVMetrics{
        .ascent = 1000,
        .descent = -200,
        .lineGap = 0,
        .xHeight = 500,
        .unitsPerEm = 1000,
    };
  }

  float scaleForPixelHeight(FontHandle /*font*/, float pixelHeight) const override {
    return pixelHeight / 1200.0f;
  }

  float scaleForEmToPixels(FontHandle /*font*/, float pixelHeight) const override {
    return pixelHeight / 1000.0f;
  }

  std::optional<UnderlineMetrics> underlineMetrics(FontHandle /*font*/) const override {
    return UnderlineMetrics{.position = -100.0, .thickness = 50.0};
  }

  std::optional<UnderlineMetrics> strikeoutMetrics(FontHandle /*font*/) const override {
    return UnderlineMetrics{.position = 300.0, .thickness = 40.0};
  }

  std::optional<SubSuperMetrics> subSuperMetrics(FontHandle /*font*/) const override {
    return std::nullopt;
  }

  Path glyphOutline(FontHandle /*font*/, int glyphIndex, float /*scale*/) const override {
    if (glyphIndex == 0) {
      return Path();
    }
    return PathBuilder().addRect(Box2d::FromXYWH(0.0, -8.0, 6.0, 8.0)).build();
  }

  bool isBitmapOnly(FontHandle /*font*/) const override { return false; }

  bool isCursive(uint32_t codepoint) const override { return codepoint == U'c'; }

  bool hasSmallCapsFeature(FontHandle /*font*/) const override { return false; }

  std::optional<BitmapGlyph> bitmapGlyph(FontHandle /*font*/, int /*glyphIndex*/,
                                         float /*scale*/) const override {
    return std::nullopt;
  }

  ShapedRun shapeRun(FontHandle /*font*/, float /*fontSizePx*/, std::string_view spanText,
                     size_t byteOffset, size_t byteLength, bool /*isVertical*/,
                     FontVariant fontVariant, bool forceLogicalOrder) const override {
    ShapedRun run;
    const size_t byteEnd = std::min(spanText.size(), byteOffset + byteLength);
    for (size_t pos = byteOffset; pos < byteEnd;) {
      const size_t cluster = pos;
      const auto [codepoint, codepointLength] = Utf8::NextCodepointLenient(spanText.substr(pos));
      pos += static_cast<size_t>(std::max(codepointLength, 1));

      TextBackend::ShapedGlyph glyph;
      glyph.glyphIndex = static_cast<int>(codepoint % 997u) + 1;
      glyph.xAdvance = 10.0;
      glyph.yAdvance = 12.0;
      glyph.xKern = run.glyphs.empty() ? 0.0 : 1.0;
      glyph.yKern = run.glyphs.empty() ? 0.0 : 2.0;
      glyph.cluster = static_cast<uint32_t>(cluster);
      glyph.fontSizeScale = fontVariant == FontVariant::SmallCaps ? 0.8f : 1.0f;
      if (codepoint >= 0x2E80) {
        glyph.xOffset = 2.0;
        glyph.yOffset = 3.0;
      }
      run.glyphs.push_back(glyph);
    }

    if (reverseClusters && !forceLogicalOrder) {
      std::reverse(run.glyphs.begin(), run.glyphs.end());
    }
    return run;
  }

  double crossSpanKern(FontHandle /*prevFont*/, float /*prevSizePx*/, FontHandle /*curFont*/,
                       float /*curSizePx*/, uint32_t /*prevCodepoint*/, uint32_t /*curCodepoint*/,
                       bool isVertical) const override {
    return isVertical ? 4.0 : 3.0;
  }
};

TextEngine MakeScriptedEngine(Registry& registry, FontManager& fontManager,
                              bool reverseClusters = false) {
  auto backend = std::make_unique<ScriptedTextBackend>();
  backend->reverseClusters = reverseClusters;
  return TextEngine(fontManager, registry, std::move(backend));
}

css::FontFace LoadResvgFontFace(const std::string& fontFilename, const std::string& familyName) {
  const std::string fontsDir = Runfiles::instance().Rlocation("third_party/resvg-test-suite/fonts");
  const std::string fontPath = fontsDir + "/" + fontFilename;

  std::ifstream file(fontPath, std::ios::binary);
  if (!file.good()) {
    ADD_FAILURE() << fontPath;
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
  source.trusted = true;

  css::FontFace face;
  face.familyName = RcString(familyName);
  face.sources.push_back(std::move(source));
  return face;
}

}  // namespace

TEST(TextEngineTest, AddFontFaceRegistersFontWithManager) {
  Registry registry;
  FontManager fontManager(registry);
  TextEngine engine = MakeScriptedEngine(registry, fontManager);

  engine.addFontFace(LoadResvgFontFace("NotoSans-Regular.ttf", "EngineAddFontFace"));

  EXPECT_TRUE(fontManager.findFont(RcString("EngineAddFontFace")));
}

TEST(TextEngineTest, SubSuperMetricsForwardsBackendResult) {
  Registry registry;
  FontManager fontManager(registry);
  auto backend = std::make_unique<FakeTextBackend>();
  backend->subSuperMetricsResult = SubSuperMetrics{
      .subscriptYOffset = 123,
      .superscriptYOffset = 456,
  };
  TextEngine engine(fontManager, registry, std::move(backend));

  const std::optional<SubSuperMetrics> metrics = engine.subSuperMetrics(FontHandle{});

  ASSERT_TRUE(metrics.has_value());
  EXPECT_EQ(metrics->subscriptYOffset, 123);
  EXPECT_EQ(metrics->superscriptYOffset, 456);
}

TEST(TextEngineHelperTest, ComputeBaselineShiftCoversBaselineKeywords) {
  const FontVMetrics metrics{
      .ascent = 1000,
      .descent = -200,
      .lineGap = 0,
      .xHeight = 500,
  };
  constexpr float kScale = 0.01f;

  EXPECT_DOUBLE_EQ(
      text_engine_detail::computeBaselineShift(DominantBaseline::Auto, metrics, kScale), 0.0);
  EXPECT_DOUBLE_EQ(
      text_engine_detail::computeBaselineShift(DominantBaseline::Alphabetic, metrics, kScale), 0.0);
  EXPECT_DOUBLE_EQ(
      text_engine_detail::computeBaselineShift(DominantBaseline::UseScript, metrics, kScale), 0.0);
  EXPECT_DOUBLE_EQ(
      text_engine_detail::computeBaselineShift(DominantBaseline::NoChange, metrics, kScale), 0.0);
  EXPECT_DOUBLE_EQ(
      text_engine_detail::computeBaselineShift(DominantBaseline::ResetSize, metrics, kScale), 0.0);
  EXPECT_NEAR(text_engine_detail::computeBaselineShift(DominantBaseline::Middle, metrics, kScale),
              2.5, 1e-6);
  EXPECT_NEAR(text_engine_detail::computeBaselineShift(DominantBaseline::Central, metrics, kScale),
              4.0, 1e-6);
  EXPECT_NEAR(text_engine_detail::computeBaselineShift(DominantBaseline::Hanging, metrics, kScale),
              8.0, 1e-6);
  EXPECT_NEAR(
      text_engine_detail::computeBaselineShift(DominantBaseline::Mathematical, metrics, kScale),
      5.0, 1e-6);
  EXPECT_NEAR(text_engine_detail::computeBaselineShift(DominantBaseline::TextTop, metrics, kScale),
              10.0, 1e-6);
  EXPECT_NEAR(
      text_engine_detail::computeBaselineShift(DominantBaseline::TextBottom, metrics, kScale), -2.0,
      1e-6);
  EXPECT_NEAR(
      text_engine_detail::computeBaselineShift(DominantBaseline::Ideographic, metrics, kScale),
      -2.0, 1e-6);

  FontVMetrics noXHeight = metrics;
  noXHeight.xHeight = 0;
  EXPECT_NEAR(text_engine_detail::computeBaselineShift(DominantBaseline::Middle, noXHeight, kScale),
              2.7, 1e-6);
}

TEST(TextEngineHelperTest, ByteMappingsAndChunkRangesUseCodepointIndices) {
  std::string text;
  std::vector<size_t> offsets;
  auto append = [&](char32_t cp) {
    offsets.push_back(text.size());
    Utf8::Append(cp, std::back_inserter(text));
  };

  append(U'A');
  for (const char32_t cp :
       {U'\u0300', U'\u0483', U'\u0591', U'\u0610', U'\u064B', U'\u0670',    U'\u06D6',
        U'\u0730', U'\u0E31', U'\u0E34', U'\u0EB1', U'\u0EB4', U'\u1AB0',    U'\u1DC0',
        U'\u20D0', U'\uFE20', U'\u200C', U'\u034F', U'\uFE00', U'\U000E0100'}) {
    append(cp);
  }
  append(U'\u200D');
  append(U'B');
  const size_t cOffsetIndex = offsets.size();
  append(U'C');
  const size_t emojiOffsetIndex = offsets.size();
  append(U'\U0001F600');
  const size_t dOffsetIndex = offsets.size();
  append(U'D');

  const auto mappings = text_engine_detail::buildByteIndexMappings(text);
  for (size_t i = 0; i < cOffsetIndex; ++i) {
    EXPECT_EQ(mappings.byteToCharIdx[offsets[i]], i) << "offset index " << i;
  }
  EXPECT_EQ(mappings.byteToCharIdx[offsets[cOffsetIndex]], cOffsetIndex);
  EXPECT_EQ(mappings.byteToCharIdx[offsets[emojiOffsetIndex]], emojiOffsetIndex);
  EXPECT_EQ(mappings.byteToCharIdx[offsets[dOffsetIndex]], dOffsetIndex);

  SmallVector<std::optional<Lengthd>, 1> xList;
  xList.resize(offsets.size());
  xList[cOffsetIndex] = Lengthd(10.0, Lengthd::Unit::None);
  xList[emojiOffsetIndex] = Lengthd(20.0, Lengthd::Unit::None);
  SmallVector<std::optional<Lengthd>, 1> yList;

  const auto chunks = text_engine_detail::findChunkRanges(text, xList, yList);

  EXPECT_THAT(chunks, ElementsAre(ChunkRangeIs(0u, offsets[cOffsetIndex]),
                                  ChunkRangeIs(offsets[cOffsetIndex], offsets[emojiOffsetIndex]),
                                  ChunkRangeIs(offsets[emojiOffsetIndex], text.size())));
}

TEST(TextEngineHelperTest, ApplyTextLengthAdjustsPerSpanSpacingAndVerticalGlyphScaling) {
  {
    std::vector<TextRun> runs = {
        {.glyphs = {{.xPosition = 10.0, .xAdvance = 10.0}, {.xPosition = 20.0, .xAdvance = 10.0}}},
    };
    components::ComputedTextComponent text;
    text.spans.resize(1);
    text.spans[0].textLength = Lengthd(40.0, Lengthd::Unit::None);
    text.spans[0].lengthAdjust = LengthAdjust::Spacing;
    const std::vector<text_engine_detail::RunPenExtent> extents = {
        {.startX = 10.0, .endX = 30.0},
    };

    text_engine_detail::applyTextLength(runs, text, extents, MakeTextParams(10.0),
                                        /*vertical=*/false, /*currentPenX=*/30.0,
                                        /*currentPenY=*/0.0);

    EXPECT_THAT(runs,
                ElementsAre(RunGlyphsAre(ElementsAre(
                    GlyphXPositionIs(DoubleEq(10.0)),
                    AllOf(GlyphXPositionIs(DoubleEq(40.0)), GlyphXAdvanceIs(DoubleEq(10.0)))))));
  }

  {
    std::vector<TextRun> runs = {
        {.glyphs = {{.yPosition = 5.0, .yAdvance = 5.0}, {.yPosition = 15.0, .yAdvance = 5.0}}},
    };
    components::ComputedTextComponent text;
    text.spans.resize(1);
    text.spans[0].textLength = Lengthd(40.0, Lengthd::Unit::None);
    text.spans[0].lengthAdjust = LengthAdjust::SpacingAndGlyphs;
    const std::vector<text_engine_detail::RunPenExtent> extents = {
        {.startY = 5.0, .endY = 25.0},
    };

    text_engine_detail::applyTextLength(runs, text, extents, MakeTextParams(10.0),
                                        /*vertical=*/true, /*currentPenX=*/0.0,
                                        /*currentPenY=*/25.0);

    EXPECT_THAT(runs, ElementsAre(RunGlyphsAre(ElementsAre(
                          GlyphYPositionIs(DoubleEq(5.0)),
                          AllOf(GlyphYPositionIs(DoubleEq(25.0)), GlyphYAdvanceIs(DoubleEq(10.0)),
                                GlyphStretchScaleYIs(FloatEq(2.0f)))))));
  }
}

TEST(TextEngineHelperTest, ApplyTextLengthAdjustsGlobalSpacing) {
  std::vector<TextRun> runs = {
      {.glyphs = {{.xPosition = 10.0, .xAdvance = 10.0}, {.xPosition = 20.0, .xAdvance = 10.0}}},
      {.glyphs = {{.xPosition = 30.0, .xAdvance = 10.0}}},
  };
  components::ComputedTextComponent text;
  text.spans.resize(2);
  TextLayoutParams params = MakeTextParams(10.0);
  params.textLength = Lengthd(50.0, Lengthd::Unit::None);
  params.lengthAdjust = LengthAdjust::Spacing;

  text_engine_detail::applyTextLength(runs, text, {}, params, /*vertical=*/false,
                                      /*currentPenX=*/40.0, /*currentPenY=*/0.0);

  EXPECT_THAT(runs, ElementsAre(RunGlyphsAre(ElementsAre(GlyphXPositionIs(DoubleEq(10.0)),
                                                         GlyphXPositionIs(DoubleEq(30.0)))),
                                RunGlyphsAre(ElementsAre(GlyphXPositionIs(DoubleEq(50.0))))));
}

std::string ZeroLengthPenRecord(const std::vector<TextGlyph>& glyphs) {
  std::ostringstream record;
  record << std::setprecision(17);
  for (const auto& glyph : glyphs) {
    record << "[" << glyph.xPosition << "," << glyph.xAdvance << "]";
  }
  return record.str();
}

void CheckParsedZeroLengthAnchor(bool full, TextAnchor anchor,
                                 const std::vector<TextGlyph>& expected) {
  std::ostringstream source;
  source << "<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 200 200' "
            "font-family='Noto Sans' font-size='48'><text id='t' x='20' y='100' "
            "textLength='0' text-anchor='"
         << anchor << "'>Text</text></svg>";
  ParseWarningSink warnings;
  auto parsed = parser::SVGParser::ParseSVG(source.str(), warnings);
  ASSERT_THAT(parsed, ParseResultIs(_));
  auto document = std::move(parsed).result();
  const auto target = document.querySelector("#t");
  ASSERT_THAT(target, testing::Optional(_));
  Registry& registry = document.registry();
  FontManager fonts(registry);
  const FontHandle font = LoadResvgFont(fonts, "NotoSans-Regular.ttf", "Noto Sans");
  ASSERT_THAT(font, Not(testing::Eq(FontHandle{})));
  std::unique_ptr<TextBackend> backend;
  if (full) {
    backend = std::make_unique<TextBackendFull>(fonts, registry);
  } else {
    backend = std::make_unique<TextBackendSimple>(fonts, registry);
  }
  TextEngine engine(fonts, registry, std::move(backend));
  const auto handle = target->unsafeEntityHandle();
  engine.prepareForElement(handle, warnings);
  const auto& geometry = engine.ensureComputedTextGeometryComponent(handle);
  ASSERT_THAT(geometry.runs, ElementsAre(RunGlyphsAre(SizeIs(expected.size()))));
  EXPECT_THAT(geometry.runs[0].font, testing::Eq(font));
  EXPECT_THAT(geometry.runs[0].glyphs,
              Each(Field("font", &TextGlyph::font,
                         testing::AnyOf(testing::Eq(FontHandle{}), testing::Eq(font)))));
  for (size_t index = 0; index < expected.size(); ++index) {
    EXPECT_THAT(geometry.runs[0].glyphs[index].xPosition,
                DoubleNear(expected[index].xPosition, 1e-8));
    EXPECT_THAT(geometry.runs[0].glyphs[index].xAdvance,
                DoubleNear(expected[index].xAdvance, 1e-8));
  }
  std::ostringstream name;
  name << (full ? "full_" : "basic_") << anchor << "_parsed_pens_advances";
  testing::Test::RecordProperty(name.str(), ZeroLengthPenRecord(geometry.runs[0].glyphs));
}

TEST(TextEngineTest, ZeroTextLengthAnchorsNotoSansUsingCompressedPenExtents) {
  for (bool full : {false, true}) {
    SCOPED_TRACE(full);
    Registry registry;
    FontManager fonts(registry);
    const FontHandle font = LoadResvgFont(fonts, "NotoSans-Regular.ttf", "Noto Sans");
    ASSERT_THAT(font, Not(testing::Eq(FontHandle{})));
    std::unique_ptr<TextBackend> backend;
    if (full) {
      backend = std::make_unique<TextBackendFull>(fonts, registry);
    } else {
      backend = std::make_unique<TextBackendSimple>(fonts, registry);
    }
    TextEngine engine(fonts, registry, std::move(backend));
    components::ComputedTextComponent text;
    auto span = MakeSpan("Text");
    span.xList = {Lengthd(20)};
    span.yList = {Lengthd(100)};
    text.spans.push_back(span);
    auto params = MakeTextParams(48);
    params.fontFamilies = {RcString("Noto Sans")};
    const auto natural = engine.layout(text, params);
    ASSERT_THAT(natural, ElementsAre(RunGlyphsAre(SizeIs(4))));
    EXPECT_THAT(natural[0].font, testing::Eq(font));
    EXPECT_THAT(natural[0].glyphs.front().xPosition, DoubleNear(20, 1e-9));
    EXPECT_THAT(natural[0].glyphs,
                Each(Field("font", &TextGlyph::font,
                           testing::AnyOf(testing::Eq(FontHandle{}), testing::Eq(font)))));
    auto compressed = natural[0].glyphs;
    const double naturalLength = compressed.back().xPosition + compressed.back().xAdvance - 20;
    const double gap = -naturalLength / 3;
    double minimum = 20;
    double maximum = 20;
    for (size_t index = 0; index < compressed.size(); ++index) {
      auto& glyph = compressed[index];
      glyph.xPosition += gap * static_cast<double>(index);
      minimum = std::min({minimum, glyph.xPosition, glyph.xPosition + glyph.xAdvance});
      maximum = std::max({maximum, glyph.xPosition, glyph.xPosition + glyph.xAdvance});
    }
    EXPECT_THAT(compressed.back().xPosition + compressed.back().xAdvance, DoubleNear(20, 1e-9));
    EXPECT_THAT(minimum, DoubleNear(compressed.back().xPosition, 1e-9));
    EXPECT_THAT(20 - minimum, DoubleNear(compressed.back().xAdvance, 1e-9));
    const std::string prefix = full ? "full_" : "basic_";
    RecordProperty(prefix + "natural_pens_advances", ZeroLengthPenRecord(natural[0].glyphs));
    RecordProperty(prefix + "compressed_pens_advances", ZeroLengthPenRecord(compressed));
    text.spans[0].textLength = Lengthd(0);
    for (TextAnchor anchor : {TextAnchor::Start, TextAnchor::Middle, TextAnchor::End}) {
      SCOPED_TRACE(anchor);
      text.spans[0].textAnchor = anchor;
      params.textAnchor = anchor;
      const auto actual = engine.layout(text, params);
      ASSERT_THAT(actual, ElementsAre(RunGlyphsAre(SizeIs(4))));
      const double alignment = anchor == TextAnchor::Middle ? minimum / 2 + maximum / 2
                               : anchor == TextAnchor::End  ? maximum
                                                            : minimum;
      for (size_t index = 0; index < compressed.size(); ++index) {
        EXPECT_THAT(actual[0].glyphs[index].xPosition,
                    DoubleNear(compressed[index].xPosition + 20 - alignment, 1e-9));
        EXPECT_THAT(actual[0].glyphs[index].xAdvance, DoubleEq(compressed[index].xAdvance));
      }
      std::ostringstream name;
      name << prefix << anchor << "_pens_advances";
      RecordProperty(name.str(), ZeroLengthPenRecord(actual[0].glyphs));
      CheckParsedZeroLengthAnchor(full, anchor, actual[0].glyphs);
    }
  }
}

TEST(TextEngineHelperTest, ApplyTextLengthAcceptsZeroGlobalSpacing) {
  std::vector<TextRun> runs = {
      {.glyphs = {{.xPosition = 10.0, .xAdvance = 10.0}, {.xPosition = 20.0, .xAdvance = 10.0}}},
  };
  components::ComputedTextComponent text;
  text.spans.resize(1);
  TextLayoutParams params = MakeTextParams(10.0);
  params.textLength = Lengthd(0.0, Lengthd::Unit::None);
  params.lengthAdjust = LengthAdjust::Spacing;

  text_engine_detail::applyTextLength(runs, text, {}, params, /*vertical=*/false,
                                      /*currentPenX=*/30.0, /*currentPenY=*/0.0);

  EXPECT_THAT(runs, ElementsAre(RunGlyphsAre(ElementsAre(GlyphXPositionIs(DoubleEq(10.0)),
                                                         GlyphXPositionIs(DoubleEq(0.0))))));
}

TEST(TextEngineHelperTest, ApplyPerSpanTextLengthAdvancesFollowingRunsUntilAbsoluteReset) {
  std::vector<TextRun> runs = {
      {.glyphs = {{.xPosition = 10.0, .xAdvance = 10.0}, {.xPosition = 20.0, .xAdvance = 10.0}}},
      {.glyphs = {{.xPosition = 30.0, .xAdvance = 10.0}}},
      {.glyphs = {{.xPosition = 40.0, .xAdvance = 10.0, .cluster = 0},
                  {.xPosition = 100.0, .xAdvance = 10.0, .cluster = 1}}},
      {.glyphs = {{.xPosition = 110.0, .xAdvance = 10.0}}},
  };
  components::ComputedTextComponent text;
  text.spans.resize(4);
  text.spans[0].textLength = Lengthd(40.0, Lengthd::Unit::None);
  text.spans[0].lengthAdjust = LengthAdjust::Spacing;
  text.spans[2].text = RcString("AB");
  text.spans[2].start = 0;
  text.spans[2].end = 2;
  text.spans[2].xList = {std::nullopt, Lengthd(100.0, Lengthd::Unit::None)};
  const std::vector<text_engine_detail::RunPenExtent> extents = {
      {.startX = 10.0, .endX = 30.0},
      {.startX = 30.0, .endX = 40.0},
      {.startX = 40.0, .endX = 110.0},
      {.startX = 110.0, .endX = 120.0},
  };

  text_engine_detail::applyTextLength(runs, text, extents, MakeTextParams(10.0),
                                      /*vertical=*/false, /*currentPenX=*/120.0,
                                      /*currentPenY=*/0.0);

  EXPECT_THAT(runs, ElementsAre(RunGlyphsAre(ElementsAre(GlyphXPositionIs(DoubleEq(10.0)),
                                                         GlyphXPositionIs(DoubleEq(40.0)))),
                                RunGlyphsAre(ElementsAre(GlyphXPositionIs(DoubleEq(50.0)))),
                                RunGlyphsAre(ElementsAre(GlyphXPositionIs(DoubleEq(60.0)),
                                                         GlyphXPositionIs(DoubleEq(100.0)))),
                                RunGlyphsAre(ElementsAre(GlyphXPositionIs(DoubleEq(110.0))))));
}

TEST(TextEngineHelperTest, ApplyPerSpanTextLengthAdvancesVerticallyUntilAbsoluteReset) {
  std::vector<TextRun> runs = {
      {.glyphs = {{.yPosition = 10.0, .yAdvance = 10.0}, {.yPosition = 20.0, .yAdvance = 10.0}}},
      {.glyphs = {{.yPosition = 30.0, .yAdvance = 10.0}}},
      {.glyphs = {{.yPosition = 40.0, .yAdvance = 10.0, .cluster = 0},
                  {.yPosition = 100.0, .yAdvance = 10.0, .cluster = 1}}},
      {.glyphs = {{.yPosition = 110.0, .yAdvance = 10.0}}},
  };
  components::ComputedTextComponent text;
  text.spans.resize(4);
  text.spans[0].textLength = Lengthd(40.0, Lengthd::Unit::None);
  text.spans[0].lengthAdjust = LengthAdjust::Spacing;
  text.spans[2].text = RcString("AB");
  text.spans[2].start = 0;
  text.spans[2].end = 2;
  text.spans[2].yList = {std::nullopt, Lengthd(100.0, Lengthd::Unit::None)};
  const std::vector<text_engine_detail::RunPenExtent> extents = {
      {.startY = 10.0, .endY = 30.0},
      {.startY = 30.0, .endY = 40.0},
      {.startY = 40.0, .endY = 110.0},
      {.startY = 110.0, .endY = 120.0},
  };

  text_engine_detail::applyTextLength(runs, text, extents, MakeTextParams(10.0),
                                      /*vertical=*/true, /*currentPenX=*/0.0,
                                      /*currentPenY=*/120.0);

  EXPECT_THAT(runs, ElementsAre(RunGlyphsAre(ElementsAre(GlyphYPositionIs(DoubleEq(10.0)),
                                                         GlyphYPositionIs(DoubleEq(40.0)))),
                                RunGlyphsAre(ElementsAre(GlyphYPositionIs(DoubleEq(50.0)))),
                                RunGlyphsAre(ElementsAre(GlyphYPositionIs(DoubleEq(60.0)),
                                                         GlyphYPositionIs(DoubleEq(100.0)))),
                                RunGlyphsAre(ElementsAre(GlyphYPositionIs(DoubleEq(110.0))))));
}

TEST(TextEngineHelperTest, ApplyTextLengthAdjustsGlobalSpacingAndGlyphsHorizontally) {
  std::vector<TextRun> runs = {
      {.glyphs = {{.xPosition = 10.0, .xAdvance = 10.0}, {.xPosition = 20.0, .xAdvance = 10.0}}},
      {.glyphs = {{.xPosition = 30.0, .xAdvance = 10.0}}},
  };
  components::ComputedTextComponent text;
  text.spans.resize(2);
  TextLayoutParams params = MakeTextParams(10.0);
  params.textLength = Lengthd(60.0, Lengthd::Unit::None);
  params.lengthAdjust = LengthAdjust::SpacingAndGlyphs;

  text_engine_detail::applyTextLength(runs, text, {}, params, /*vertical=*/false,
                                      /*currentPenX=*/40.0, /*currentPenY=*/0.0);

  EXPECT_THAT(runs, ElementsAre(RunGlyphsAre(ElementsAre(AllOf(GlyphXPositionIs(DoubleEq(10.0)),
                                                               GlyphXAdvanceIs(DoubleEq(20.0)),
                                                               GlyphStretchScaleXIs(FloatEq(2.0f))),
                                                         GlyphXPositionIs(DoubleEq(30.0)))),
                                RunGlyphsAre(ElementsAre(GlyphXPositionIs(DoubleEq(50.0))))));
}

TEST(TextEngineHelperTest, ApplyTextAnchorSkipsOnPathRunsAndUsesFirstGlyphSpanAnchor) {
  std::vector<TextRun> runs = {
      {},
      {.glyphs = {{.xPosition = 10.0, .xAdvance = 5.0}}},
      {.glyphs = {{.xPosition = 100.0, .xAdvance = 10.0}}, .onPath = true},
  };
  components::ComputedTextComponent text;
  text.spans.resize(3);
  text.spans[1].textAnchor = TextAnchor::End;
  std::vector<text_engine_detail::ChunkBoundary> chunks = {
      {.runIndex = 0, .glyphIndex = 0, .textAnchor = TextAnchor::Start},
  };

  text_engine_detail::applyTextAnchor(runs, chunks, text, /*vertical=*/false);

  EXPECT_THAT(chunks, ElementsAre(ChunkTextAnchorIs(TextAnchor::End)));
  EXPECT_THAT(runs, ElementsAre(RunGlyphsAre(IsEmpty()),
                                RunGlyphsAre(ElementsAre(GlyphXPositionIs(DoubleEq(5.0)))),
                                RunGlyphsAre(ElementsAre(GlyphXPositionIs(DoubleEq(100.0))))));
}

TEST(TextEngineHelperTest, ApplyTextAnchorAdjustsVerticalMiddleChunks) {
  std::vector<TextRun> runs = {
      {.glyphs = {{.yPosition = 0.0, .yAdvance = 10.0}, {.yPosition = 10.0, .yAdvance = 10.0}}},
  };
  components::ComputedTextComponent text;
  text.spans.resize(1);
  text.spans[0].textAnchor = TextAnchor::Middle;
  std::vector<text_engine_detail::ChunkBoundary> chunks = {
      {.runIndex = 0, .glyphIndex = 0, .textAnchor = TextAnchor::Start},
  };

  text_engine_detail::applyTextAnchor(runs, chunks, text, /*vertical=*/true);

  EXPECT_THAT(chunks, ElementsAre(ChunkTextAnchorIs(TextAnchor::Middle)));
  EXPECT_THAT(runs, ElementsAre(RunGlyphsAre(ElementsAre(GlyphYPositionIs(DoubleEq(-10.0)),
                                                         GlyphYPositionIs(DoubleEq(0.0))))));
}

TEST(TextEngineHelperTest, ApplyTextAnchorLeavesEmptyEndChunksUnchanged) {
  std::vector<TextRun> runs = {
      {},
      {.glyphs = {{.xPosition = 20.0, .xAdvance = 10.0}}, .onPath = true},
  };
  components::ComputedTextComponent text;
  text.spans.resize(2);
  text.spans[1].textAnchor = TextAnchor::End;
  std::vector<text_engine_detail::ChunkBoundary> chunks = {
      {.runIndex = 0, .glyphIndex = 0, .textAnchor = TextAnchor::End},
  };

  text_engine_detail::applyTextAnchor(runs, chunks, text, /*vertical=*/false);

  EXPECT_THAT(chunks, ElementsAre(ChunkTextAnchorIs(TextAnchor::End)));
  EXPECT_THAT(runs, ElementsAre(RunGlyphsAre(IsEmpty()),
                                RunGlyphsAre(ElementsAre(GlyphXPositionIs(DoubleEq(20.0))))));
}

TEST(TextEngineHelperTest, ComputeSpanBaselineShiftUsesFontMetricsAndLengthFallbacks) {
  using BSK = components::ComputedTextComponent::TextSpan::BaselineShiftKeyword;

  TextLayoutParams params = MakeTextParams(10.0);

  FakeTextBackend backendWithMetrics;
  backendWithMetrics.subSuperMetricsResult = SubSuperMetrics{
      .subscriptYOffset = 200,
      .superscriptYOffset = 300,
  };
  components::ComputedTextComponent::TextSpan span;
  span.baselineShiftKeyword = BSK::Sub;
  span.baselineShift = Lengthd(-0.33, Lengthd::Unit::Em);
  span.ancestorBaselineShifts.push_back(
      {BSK::Super, Lengthd(0.4, Lengthd::Unit::Em),
       std::make_shared<const FontMetrics>(FontMetrics::DefaultsWithFontSize(20.0))});
  span.ancestorBaselineShifts.push_back(
      {BSK::Sub, Lengthd(-0.33, Lengthd::Unit::Em),
       std::make_shared<const FontMetrics>(FontMetrics::DefaultsWithFontSize(30.0))});
  span.ancestorBaselineShifts.push_back(
      {BSK::Length, Lengthd(3.0, Lengthd::Unit::None),
       std::make_shared<const FontMetrics>(FontMetrics::DefaultsWithFontSize(12.0))});

  EXPECT_NEAR(text_engine_detail::computeSpanBaselineShiftPx(backendWithMetrics, span, FontHandle{},
                                                             0.01f, params),
              1.0, 1e-6);

  FakeTextBackend backendWithoutMetrics;
  components::ComputedTextComponent::TextSpan fallbackSpan;
  fallbackSpan.fontSize = Lengthd(20.0, Lengthd::Unit::Px);
  fallbackSpan.baselineShiftKeyword = BSK::Super;
  fallbackSpan.baselineShift = Lengthd(0.5, Lengthd::Unit::Em);
  fallbackSpan.ancestorBaselineShifts.push_back(
      {BSK::Sub, Lengthd(-0.33, Lengthd::Unit::Em),
       std::make_shared<const FontMetrics>(FontMetrics::DefaultsWithFontSize(20.0))});

  EXPECT_NEAR(text_engine_detail::computeSpanBaselineShiftPx(backendWithoutMetrics, fallbackSpan,
                                                             FontHandle{}, 0.01f, params),
              3.4, 1e-6);
}

TEST(TextEngineTest, CachedGeometryApisFilterToRequestedSubtree) {
  Registry registry;
  FontManager fontManager(registry);
  TextEngine engine = MakeScriptedEngine(registry, fontManager);

  const Entity root = registry.create();
  const Entity child = registry.create();
  const Entity outside = registry.create();
  registry.emplace<donner::components::TreeComponent>(root, xml::XMLQualifiedNameRef("text"));
  registry.emplace<donner::components::TreeComponent>(child, xml::XMLQualifiedNameRef("tspan"));
  registry.emplace<donner::components::TreeComponent>(outside, xml::XMLQualifiedNameRef("text"));
  registry.get<donner::components::TreeComponent>(root).appendChild(registry, child);
  registry.emplace<components::TextRootComponent>(root);

  components::ComputedTextGeometryComponent cache;
  cache.glyphs.push_back(components::ComputedTextGeometryComponent::GlyphGeometry{
      .sourceEntity = root,
      .path = PathBuilder().addRect(Box2d::FromXYWH(0.0, 0.0, 5.0, 5.0)).build(),
      .extent = Box2d::FromXYWH(0.0, 0.0, 5.0, 5.0),
  });
  cache.glyphs.push_back(components::ComputedTextGeometryComponent::GlyphGeometry{
      .sourceEntity = child,
      .path = PathBuilder().addRect(Box2d::FromXYWH(10.0, 0.0, 5.0, 5.0)).build(),
      .extent = Box2d::FromXYWH(10.0, 0.0, 5.0, 5.0),
  });
  cache.glyphs.push_back(components::ComputedTextGeometryComponent::GlyphGeometry{
      .sourceEntity = outside,
      .path = PathBuilder().addRect(Box2d::FromXYWH(100.0, 0.0, 5.0, 5.0)).build(),
      .extent = Box2d::FromXYWH(100.0, 0.0, 5.0, 5.0),
  });
  cache.characters.push_back(components::ComputedTextGeometryComponent::CharacterGeometry{
      .sourceEntity = root,
      .startPosition = Vector2d(0.0, 0.0),
      .endPosition = Vector2d(5.0, 0.0),
      .extent = Box2d::FromXYWH(0.0, 0.0, 5.0, 5.0),
      .rotation = 0.0,
      .advance = 5.0,
      .rendered = true,
      .hasExtent = true,
  });
  cache.characters.push_back(components::ComputedTextGeometryComponent::CharacterGeometry{
      .sourceEntity = child,
      .startPosition = Vector2d(10.0, 0.0),
      .endPosition = Vector2d(16.0, 0.0),
      .extent = Box2d::FromXYWH(10.0, 0.0, 6.0, 5.0),
      .rotation = 15.0,
      .advance = 6.0,
      .rendered = true,
      .hasExtent = true,
  });
  cache.characters.push_back(components::ComputedTextGeometryComponent::CharacterGeometry{
      .sourceEntity = outside,
      .startPosition = Vector2d(100.0, 0.0),
      .endPosition = Vector2d(108.0, 0.0),
      .extent = Box2d::FromXYWH(100.0, 0.0, 8.0, 5.0),
      .rotation = 30.0,
      .advance = 8.0,
      .rendered = true,
      .hasExtent = true,
  });
  cache.inkBounds = Box2d::FromXYWH(0.0, 0.0, 105.0, 5.0);
  cache.emBoxBounds = Box2d::FromXYWH(0.0, -10.0, 16.0, 20.0);
  cache.objectBoundsByEntity.emplace(child, Box2d::FromXYWH(10.0, 0.0, 5.0, 5.0));
  registry.emplace<components::ComputedTextGeometryComponent>(root, std::move(cache));

  const EntityHandle rootHandle(registry, root);
  const EntityHandle childHandle(registry, child);
  EXPECT_EQ(engine.computedGlyphPaths(rootHandle).size(), 2u);
  EXPECT_EQ(engine.computedGlyphPaths(childHandle).size(), 1u);
  EXPECT_EQ(engine.getNumberOfChars(rootHandle), 2);
  EXPECT_EQ(engine.getNumberOfChars(childHandle), 1);
  EXPECT_DOUBLE_EQ(engine.getComputedTextLength(rootHandle), 11.0);
  EXPECT_THAT(engine.getSubStringLength(rootHandle, 1, 99),
              testing::Optional(testing::DoubleEq(6.0)));
  EXPECT_EQ(engine.getStartPositionOfChar(childHandle, 0), Vector2d(10.0, 0.0));
  EXPECT_EQ(engine.getStartPositionOfChar(childHandle, 1), std::nullopt);
  EXPECT_EQ(engine.getEndPositionOfChar(childHandle, 0), Vector2d(16.0, 0.0));
  EXPECT_EQ(engine.getEndPositionOfChar(childHandle, 1), std::nullopt);
  EXPECT_EQ(engine.getExtentOfChar(childHandle, 0), Box2d::FromXYWH(10.0, 0.0, 6.0, 5.0));
  EXPECT_EQ(engine.getExtentOfChar(childHandle, 1), std::nullopt);
  EXPECT_THAT(engine.getRotationOfChar(childHandle, 0), testing::Optional(testing::DoubleEq(15.0)));
  EXPECT_EQ(engine.getRotationOfChar(childHandle, 1), std::nullopt);
  EXPECT_EQ(engine.getSubStringLength(childHandle, 1, 1), std::nullopt);
  EXPECT_EQ(engine.getCharNumAtPosition(rootHandle, Vector2d(12.0, 2.0)), 1);
  EXPECT_EQ(engine.getCharNumAtPosition(rootHandle, Vector2d(90.0, 2.0)), -1);
  EXPECT_EQ(engine.computedObjectBoundingBox(rootHandle), Box2d::FromXYWH(0.0, -10.0, 16.0, 20.0));
  EXPECT_EQ(engine.computedObjectBoundingBox(childHandle), Box2d::FromXYWH(10.0, 0.0, 5.0, 5.0));
}

TEST(TextEngineTest, ScriptedHorizontalLayoutCoversChunkAndSpanPositioningBranches) {
  Registry registry;
  FontManager fontManager(registry);
  TextEngine engine = MakeScriptedEngine(registry, fontManager);

  components::ComputedTextComponent text;
  auto span1 = MakeSpan("A");
  span1.xList = {Lengthd(10.0, Lengthd::Unit::None)};
  span1.yList = {Lengthd(20.0, Lengthd::Unit::None)};
  span1.dxList = {Lengthd(1.0, Lengthd::Unit::None)};
  span1.dyList = {Lengthd(2.0, Lengthd::Unit::None)};

  auto span2 = MakeSpan("B c");
  span2.startsNewChunk = false;
  span2.xList = {std::nullopt, std::nullopt, Lengthd(80.0, Lengthd::Unit::None)};
  span2.yList = {std::nullopt, std::nullopt, Lengthd(40.0, Lengthd::Unit::None)};
  span2.dxList = {std::nullopt, Lengthd(1.0, Lengthd::Unit::None),
                  Lengthd(2.0, Lengthd::Unit::None)};
  span2.dyList = {std::nullopt, Lengthd(3.0, Lengthd::Unit::None),
                  Lengthd(4.0, Lengthd::Unit::None)};
  span2.rotateList = {5.0, 15.0};
  span2.letterSpacingPx = 2.0;
  span2.wordSpacingPx = 5.0;

  text.spans.push_back(std::move(span1));
  text.spans.push_back(std::move(span2));

  const auto runs = engine.layout(text, MakeTextParams(20.0));

  EXPECT_THAT(
      runs,
      ElementsAre(RunGlyphsAre(ElementsAre(
                      AllOf(GlyphXPositionIs(DoubleEq(11.0)), GlyphYPositionIs(DoubleEq(22.0))))),
                  RunGlyphsAre(ElementsAre(
                      AllOf(GlyphXPositionIs(DoubleEq(24.0)), GlyphRotateDegreesIs(DoubleEq(5.0))),
                      AllOf(GlyphXPositionIs(DoubleEq(38.0)), GlyphRotateDegreesIs(DoubleEq(15.0))),
                      AllOf(GlyphXPositionIs(DoubleEq(82.0)), GlyphYPositionIs(DoubleEq(44.0)),
                            GlyphRotateDegreesIs(DoubleEq(15.0)))))));
}

TEST(TextEngineTest, OnlyAppliedVariationChangesBreakCrossSpanKerning) {
  Registry registry;
  FontManager fontManager(registry);
  fontManager.addFontFace(LoadResvgFontFace(
      "case-scoped/text/font-variation-settings/RobotoFlex.subset.ttf", "Variable Face"));
  TextEngine engine = MakeScriptedEngine(registry, fontManager);
  constexpr uint32_t kWeight = 0x77676874u;
  constexpr uint32_t kUnknownAxis = 0x5a5a5a5au;

  const auto secondGlyphPosition = [&](const char* family, uint32_t axis, double firstValue,
                                       double secondValue) {
    components::ComputedTextComponent text;
    auto first = MakeSpan("A");
    EXPECT_THAT(first.fontVariationSettings.set(axis, firstValue), testing::IsTrue());
    text.spans.push_back(std::move(first));
    auto second = MakeSpan("V");
    second.startsNewChunk = false;
    EXPECT_THAT(second.fontVariationSettings.set(axis, secondValue), testing::IsTrue());
    text.spans.push_back(std::move(second));

    TextLayoutParams params = MakeTextParams(20.0);
    params.fontFamilies = {RcString(family)};
    const auto runs = engine.layout(text, params);
    EXPECT_THAT(
        runs, ElementsAre(RunGlyphsAre(SizeIs(1)), RunGlyphsAre(ElementsAre(GlyphXPositionIs(_)))));
    return runs.size() == 2 && runs[1].glyphs.size() == 1 ? runs[1].glyphs[0].xPosition : -1.0;
  };

  EXPECT_THAT(secondGlyphPosition("Variable Face", kWeight, 100.0, 100.0), DoubleEq(13.0));
  EXPECT_THAT(secondGlyphPosition("Variable Face", kWeight, 100.0, 700.0), DoubleEq(10.0));
  // Both values clamp to the axis maximum of 1000.
  EXPECT_THAT(secondGlyphPosition("Variable Face", kWeight, 1000.0, 2000.0), DoubleEq(13.0));
  EXPECT_THAT(secondGlyphPosition("Variable Face", kUnknownAxis, 1.0, 2.0), DoubleEq(13.0));
  // The built-in fallback face is static.
  EXPECT_THAT(secondGlyphPosition("Missing Face", kWeight, 100.0, 700.0), DoubleEq(13.0));
}

// CSS Fonts 4 limits font-weight and font-stretch to the ranges that the matched rule declares.
// font-variation-settings is not limited, and an omitted descriptor allows the font's own range.
TEST(TextEngineTest, DeclaredFaceRangesLimitAutomaticVariations) {
  constexpr uint32_t kWeight = 0x77676874u;
  constexpr uint32_t kWidth = 0x77647468u;
  const auto applied = [&](bool declared, std::optional<double> explicitWeight) {
    Registry registry;
    FontManager fontManager(registry);
    css::FontFace face = LoadResvgFontFace(
        "case-scoped/text/font-variation-settings/RobotoFlex.subset.ttf", "Variable Face");
    face.fontWeight = 300;
    face.fontWeightMaximum = 500;
    face.fontStretchPercentRange = std::pair{90.0, 110.0};
    face.fontWeightDeclared = declared;
    face.fontStretchDeclared = declared;
    fontManager.addFontFace(face);
    TextEngine engine = MakeScriptedEngine(registry, fontManager);
    components::ComputedTextComponent text;
    auto span = MakeSpan("A");
    span.fontWeight = 900;
    span.fontStretch = FontStretch::Condensed;
    if (explicitWeight) {
      EXPECT_THAT(span.fontVariationSettings.set(kWeight, *explicitWeight), testing::IsTrue());
    }
    text.spans.push_back(std::move(span));
    TextLayoutParams params = MakeTextParams(20.0);
    params.fontFamilies = {RcString("Variable Face")};
    const auto runs = engine.layout(text, params);
    EXPECT_THAT(runs, testing::SizeIs(1));
    const FontVariationSettings result =
        runs.empty()
            ? FontVariationSettings{}
            : engine.appliedFontVariations(runs.front().font, runs.front().fontVariationSettings);
    return std::pair{result.value(kWeight), result.value(kWidth)};
  };
  EXPECT_THAT(applied(true, std::nullopt),
              testing::Pair(testing::Optional(500.0), testing::Optional(90.0)));
  EXPECT_THAT(applied(true, 900.0),
              testing::Pair(testing::Optional(900.0), testing::Optional(90.0)));
  EXPECT_THAT(applied(false, std::nullopt),
              testing::Pair(testing::Optional(900.0), testing::Optional(75.0)));
}

TEST(TextEngineTest, OpticalSizingControlsAutomaticButNotExplicitAxis) {
  Registry registry;
  FontManager fontManager(registry);
  TextEngine engine = MakeScriptedEngine(registry, fontManager);
  constexpr uint32_t kOpticalSize = 0x6f70737au;

  const auto effectiveVariations = [&](bool automatic, std::optional<double> explicitValue) {
    components::ComputedTextComponent text;
    auto span = MakeSpan("A");
    span.fontOpticalSizing = automatic;
    if (explicitValue) {
      EXPECT_THAT(span.fontVariationSettings.set(kOpticalSize, *explicitValue), testing::IsTrue());
    }
    text.spans.push_back(std::move(span));
    const auto runs = engine.layout(text, MakeTextParams(20.0));
    EXPECT_THAT(runs, ElementsAre(RunGlyphsAre(SizeIs(1))));
    return runs.empty() ? FontVariationSettings{} : runs.front().fontVariationSettings;
  };

  EXPECT_THAT(effectiveVariations(true, std::nullopt).value(kOpticalSize), testing::Optional(20.0));
  EXPECT_THAT(effectiveVariations(false, std::nullopt).value(kOpticalSize), Eq(std::nullopt));
  EXPECT_THAT(effectiveVariations(false, 144.0).value(kOpticalSize), testing::Optional(144.0));
}

TEST(TextEngineTest, ScriptedSupplementaryCoordinatesUseCodepointSlot) {
  Registry registry;
  FontManager fontManager(registry);
  TextEngine engine = MakeScriptedEngine(registry, fontManager);

  std::string textValue = "A";
  Utf8::Append(U'\U0001F600', std::back_inserter(textValue));
  textValue += "B";

  components::ComputedTextComponent text;
  auto span = MakeSpan(textValue);
  span.xList = {Lengthd(0.0, Lengthd::Unit::None), std::nullopt,
                Lengthd(70.0, Lengthd::Unit::None)};
  span.yList = {Lengthd(0.0, Lengthd::Unit::None), std::nullopt,
                Lengthd(90.0, Lengthd::Unit::None)};
  text.spans.push_back(std::move(span));

  const auto runs = engine.layout(text, MakeTextParams(20.0));

  EXPECT_THAT(runs,
              ElementsAre(RunGlyphsAre(ElementsAre(
                  GlyphXPositionIs(DoubleEq(0.0)), GlyphXPositionIs(DoubleEq(13.0)),
                  AllOf(GlyphXPositionIs(DoubleEq(70.0)), GlyphYPositionIs(DoubleEq(90.0)))))));
}

TEST(TextEngineTest, ScriptedVerticalLayoutCoversSidewaysUprightSpacingAndRotation) {
  Registry registry;
  FontManager fontManager(registry);
  TextEngine engine = MakeScriptedEngine(registry, fontManager);

  std::string textValue = "A";
  Utf8::Append(U'\u65E5', std::back_inserter(textValue));
  textValue += " ";

  components::ComputedTextComponent text;
  auto span = MakeSpan(textValue);
  span.xList = {Lengthd(100.0, Lengthd::Unit::None), Lengthd(110.0, Lengthd::Unit::None)};
  span.yList = {Lengthd(10.0, Lengthd::Unit::None), Lengthd(40.0, Lengthd::Unit::None)};
  span.dxList = {Lengthd(1.0, Lengthd::Unit::None), Lengthd(2.0, Lengthd::Unit::None)};
  span.dyList = {Lengthd(3.0, Lengthd::Unit::None), Lengthd(4.0, Lengthd::Unit::None)};
  span.rotateList = {7.0, 17.0};
  span.letterSpacingPx = 2.0;
  span.wordSpacingPx = 5.0;
  text.spans.push_back(std::move(span));

  TextLayoutParams params = MakeTextParams(20.0);
  params.writingMode = WritingMode::VerticalRl;
  const auto runs = engine.layout(text, params);

  EXPECT_THAT(runs, ElementsAre(RunGlyphsAre(ElementsAre(
                        GlyphRotateDegreesIs(DoubleEq(97.0)),
                        AllOf(GlyphRotateDegreesIs(DoubleEq(17.0)),
                              GlyphXPositionIs(DoubleEq(114.0)), GlyphYPositionIs(DoubleEq(47.0))),
                        GlyphRotateDegreesIs(DoubleEq(107.0))))));
  ASSERT_THAT(runs, ElementsAre(RunGlyphsAre(SizeIs(3))));
  EXPECT_THAT(runs[0].glyphs[2].yPosition, Gt(runs[0].glyphs[1].yPosition));
}

// Sideways glyphs sit on the central baseline: halfway between ascent and descent in font units,
// scaled by the em scale and not normalized to a 1em box. The scripted font has ascent 1000,
// descent -200 and 1000 units per em, so at 20px the alphabetic baseline sits
// (1000 - 200) / 2 * 20 / 1000 = 8px line-under (left) of the inline-axis position in both
// vertical writing modes. The em scale is a float, hence the small tolerance.
TEST(TextEngineTest, SidewaysVerticalGlyphCentersOnAscentDescentMidpoint) {
  Registry registry;
  FontManager fontManager(registry);
  TextEngine engine = MakeScriptedEngine(registry, fontManager);

  for (const WritingMode mode : {WritingMode::VerticalRl, WritingMode::VerticalLr}) {
    SCOPED_TRACE(testing::Message() << "writingMode=" << mode);
    components::ComputedTextComponent text;
    auto span = MakeSpan("A");
    span.xList = {Lengthd(100.0, Lengthd::Unit::None)};
    span.yList = {Lengthd(10.0, Lengthd::Unit::None)};
    text.spans.push_back(std::move(span));

    TextLayoutParams params = MakeTextParams(20.0);
    params.writingMode = mode;
    const auto runs = engine.layout(text, params);

    EXPECT_THAT(runs,
                ElementsAre(RunGlyphsAre(ElementsAre(AllOf(GlyphRotateDegreesIs(DoubleEq(90.0)),
                                                           GlyphXPositionIs(DoubleNear(92.0, 1e-5)),
                                                           GlyphYPositionIs(DoubleEq(10.0)))))));
  }
}

TEST(TextEngineTest, ProviderPrefersAutomaticCanvasOverCallerViewBoxForViewportUnits) {
  ParseWarningSink warnings;
  auto parsed = parser::SVGParser::ParseSVG(
      R"(<svg xmlns="http://www.w3.org/2000/svg" width="200" height="100"
              viewBox="0 0 100 50">
           <text id="t" style="font-size:20px;line-height:10vw">A</text>
         </svg>)",
      warnings);
  ASSERT_THAT(parsed, ParseResultIs(_));
  auto document = std::move(parsed).result();
  Registry& registry = document.registry();
  FontManager fonts(registry);
  TextEngine engine = MakeScriptedEngine(registry, fonts);
  const EntityHandle text = document.querySelector("#t")->unsafeEntityHandle();
  engine.prepareForElement(text, warnings);
  TextEngine::installFontMetricsProvider(registry, engine);
  const auto& provider = registry.ctx().get<FontMetricsProvider>();

  const FontMetrics metrics =
      provider.resolveReadOnly(registry, text.entity(), Box2d::FromXYWH(0, 0, 100, 50));
  EXPECT_THAT(metrics.viewportSize, testing::Optional(Vector2Eq(200, 100)));
  EXPECT_THAT(metrics.lhPx, testing::Optional(DoubleNear(20.0, 1e-6)));
}

// Lays out one span at (100, 100) with the full text backend, the given families and writing mode.
std::vector<TextRun> LayOutFull(Registry& registry, FontManager& fontManager, std::string_view utf8,
                                SmallVector<RcString, 1> families,
                                WritingMode mode = WritingMode::HorizontalTb) {
  TextEngine engine(fontManager, registry,
                    std::make_unique<TextBackendFull>(fontManager, registry));
  components::ComputedTextComponent text;
  auto span = MakeSpan(std::string(utf8));
  span.xList.push_back(Lengthd(100.0, Lengthd::Unit::None));
  span.yList.push_back(Lengthd(100.0, Lengthd::Unit::None));
  text.spans.push_back(std::move(span));
  TextLayoutParams params = MakeTextParams(20.0);
  params.fontFamilies = std::move(families);
  params.writingMode = mode;
  return engine.layout(text, params);
}

/// Returns source clusters in horizontal visual order without assuming glyph storage order.
std::vector<uint32_t> VisualClusters(const std::vector<TextRun>& runs) {
  std::vector<std::pair<double, uint32_t>> positioned;
  for (const TextRun& run : runs) {
    for (const TextGlyph& glyph : run.glyphs) {
      positioned.emplace_back(glyph.xPosition, glyph.cluster);
    }
  }
  std::stable_sort(positioned.begin(), positioned.end());
  std::vector<uint32_t> result;
  for (const auto& entry : positioned) {
    result.push_back(entry.second);
  }
  return result;
}

/// Lays out normal horizontal text through either font backend with the same paragraph inputs.
std::vector<TextRun> LayOutNormalBidi(Registry& registry, FontManager& fonts,
                                      std::string_view source, bool full,
                                      Direction direction = Direction::Ltr,
                                      bool bidiOverride = false) {
  std::unique_ptr<TextBackend> backend;
  if (full) {
    backend = std::make_unique<TextBackendFull>(fonts, registry);
  } else {
    backend = std::make_unique<TextBackendSimple>(fonts, registry);
  }
  TextEngine engine(fonts, registry, std::move(backend));
  components::ComputedTextComponent text;
  text.spans.push_back(MakeSpan(std::string(source)));
  auto params = MakeTextParams(32.0);
  params.fontFamilies = {RcString("Bidi Font")};
  params.direction = direction;
  params.bidiOverride = bidiOverride;
  return engine.layout(text, params);
}

TEST(TextEngineTest, BidiNormalLatinAndArabicUseSeparateRunDirections) {
  Registry registry;
  FontManager fonts(registry);
  ASSERT_THAT(static_cast<bool>(LoadResvgFont(fonts, "Amiri-Regular.ttf", "Bidi Font")),
              testing::IsTrue());

  for (const bool full : {false, true}) {
    SCOPED_TRACE(testing::Message() << "full=" << full);
    // The paragraph is left to right; only the two Arabic letters reverse visually.
    const auto runs = LayOutNormalBidi(registry, fonts, "ab مر.", full);
    EXPECT_THAT(VisualClusters(runs), ElementsAre(0u, 1u, 2u, 5u, 3u, 7u));
  }
}

TEST(TextEngineTest, BidiNormalArabicFirstDoesNotReverseTheLatinRunOrFinalPunctuation) {
  Registry registry;
  FontManager fonts(registry);
  ASSERT_THAT(static_cast<bool>(LoadResvgFont(fonts, "Amiri-Regular.ttf", "Bidi Font")),
              testing::IsTrue());

  for (const bool full : {false, true}) {
    SCOPED_TRACE(testing::Message() << "full=" << full);
    // SVG's default paragraph direction stays left to right even when Arabic appears first.
    const auto runs = LayOutNormalBidi(registry, fonts, "مر ab.", full);
    EXPECT_THAT(VisualClusters(runs), ElementsAre(2u, 0u, 4u, 5u, 6u, 7u));
  }
}

TEST(TextEngineTest, BidiRtlParagraphSendsTrailingPunctuationToTheLineStart) {
  Registry registry;
  FontManager fonts(registry);
  ASSERT_THAT(static_cast<bool>(LoadResvgFont(fonts, "Amiri-Regular.ttf", "Bidi Font")),
              testing::IsTrue());

  for (const bool full : {false, true}) {
    SCOPED_TRACE(testing::Message() << "full=" << full);
    // Without Arabic, a left-to-right paragraph would keep source order; `direction: rtl` makes
    // the period a right-to-left neutral at the visual start.
    EXPECT_THAT(VisualClusters(LayOutNormalBidi(registry, fonts, "ab.", full)),
                ElementsAre(0u, 1u, 2u));
    EXPECT_THAT(VisualClusters(LayOutNormalBidi(registry, fonts, "ab.", full, Direction::Rtl)),
                ElementsAre(2u, 0u, 1u));
    // Arabic first: the rtl paragraph places it rightmost, after the Latin word.
    EXPECT_THAT(VisualClusters(LayOutNormalBidi(registry, fonts, "مر ab.", full, Direction::Rtl)),
                ElementsAre(7u, 5u, 6u, 4u, 2u, 0u));
  }
}

TEST(TextEngineTest, BidiOverrideReversesEveryCharacterOfAnRtlParagraph) {
  Registry registry;
  FontManager fonts(registry);
  ASSERT_THAT(static_cast<bool>(LoadResvgFont(fonts, "Amiri-Regular.ttf", "Bidi Font")),
              testing::IsTrue());

  for (const bool full : {false, true}) {
    SCOPED_TRACE(testing::Message() << "full=" << full);
    const auto runs = LayOutNormalBidi(registry, fonts, "ab مر.", full, Direction::Rtl,
                                       /*bidiOverride=*/true);
    EXPECT_THAT(VisualClusters(runs), ElementsAre(7u, 5u, 3u, 2u, 1u, 0u));
  }
}

TEST(TextEngineTest, BidiPaintOnlySpanBoundaryPreservesArabicJoiningAndPlacement) {
  Registry registry;
  FontManager fonts(registry);
  ASSERT_THAT(static_cast<bool>(LoadResvgFont(fonts, "Amiri-Regular.ttf", "Bidi Font")),
              testing::IsTrue());
  TextEngine engine(fonts, registry, std::make_unique<TextBackendFull>(fonts, registry));
  auto params = MakeTextParams(32.0);
  params.fontFamilies = {RcString("Bidi Font")};

  components::ComputedTextComponent whole;
  whole.spans.push_back(MakeSpan("مرحبا"));
  components::ComputedTextComponent split;
  split.spans.push_back(MakeSpan("مر"));
  auto trailing = MakeSpan("حبا");
  trailing.startsNewChunk = false;
  trailing.paintOrder.order = {PaintComponent::Stroke, PaintComponent::Fill,
                               PaintComponent::Markers};
  split.spans.push_back(std::move(trailing));

  const auto wholeRuns = engine.layout(whole, params);
  const auto splitRuns = engine.layout(split, params);
  ASSERT_THAT(wholeRuns, ElementsAre(RunGlyphsAre(Not(IsEmpty()))));
  ASSERT_THAT(splitRuns, SizeIs(2));
  const auto logicalGlyphs = [](const std::vector<TextRun>& runs,
                                const components::ComputedTextComponent& text) {
    std::vector<TextGlyph> result;
    uint32_t byteOffset = 0;
    for (size_t runIndex = 0; runIndex < runs.size(); ++runIndex) {
      for (TextGlyph glyph : runs[runIndex].glyphs) {
        glyph.cluster += byteOffset;
        result.push_back(glyph);
      }
      byteOffset += text.spans[runIndex].end - text.spans[runIndex].start;
    }
    std::stable_sort(result.begin(), result.end(),
                     [](const TextGlyph& a, const TextGlyph& b) { return a.cluster < b.cluster; });
    return result;
  };
  const auto expected = logicalGlyphs(wholeRuns, whole);
  const auto actual = logicalGlyphs(splitRuns, split);
  ASSERT_THAT(actual, SizeIs(expected.size()));
  for (size_t index = 0; index < expected.size(); ++index) {
    SCOPED_TRACE(testing::Message()
                 << "glyph=" << index << ", cluster=" << expected[index].cluster);
    EXPECT_THAT(actual[index], AllOf(Field("cluster", &TextGlyph::cluster, expected[index].cluster),
                                     GlyphIndexIs(expected[index].glyphIndex),
                                     GlyphXPositionIs(DoubleEq(expected[index].xPosition)),
                                     GlyphYPositionIs(DoubleEq(expected[index].yPosition)),
                                     GlyphXAdvanceIs(DoubleEq(expected[index].xAdvance))));
  }
}

TEST(TextEngineTest, BidiNormalDisplacementsAndRotationsUseLogicalCodepointSlots) {
  Registry registry;
  FontManager fonts(registry);
  ASSERT_THAT(static_cast<bool>(LoadResvgFont(fonts, "Amiri-Regular.ttf", "Bidi Font")),
              testing::IsTrue());
  for (const bool full : {false, true}) {
    SCOPED_TRACE(full);
    std::unique_ptr<TextBackend> backend;
    if (full) {
      backend = std::make_unique<TextBackendFull>(fonts, registry);
    } else {
      backend = std::make_unique<TextBackendSimple>(fonts, registry);
    }
    TextEngine engine(fonts, registry, std::move(backend));
    components::ComputedTextComponent text;
    text.spans.push_back(MakeSpan("A😀مرB"));
    auto params = MakeTextParams(32);
    params.fontFamilies = {RcString("Bidi Font")};
    const auto natural = engine.layout(text, params);
    auto& span = text.spans.front();
    for (const double dx : {0, 3, 5, 7, 11}) {
      span.dxList.push_back(Lengthd(dx));
    }
    span.rotateList = {0, 10, 20, 30, 40};
    const auto shifted = engine.layout(text, params);
    ASSERT_THAT(natural, ElementsAre(RunGlyphsAre(SizeIs(5))));
    ASSERT_THAT(shifted, ElementsAre(RunGlyphsAre(SizeIs(5))));
    const uint32_t clusters[] = {0, 1, 5, 7, 9};
    const double shifts[] = {0, 3, 8, 15, 26};
    for (size_t index = 0; index < 5; ++index) {
      const auto at = [&](const auto& runs) {
        const auto& glyphs = runs.front().glyphs;
        return std::find_if(glyphs.begin(), glyphs.end(), [&](const TextGlyph& glyph) {
          return glyph.cluster == clusters[index];
        });
      };
      const auto before = at(natural);
      const auto after = at(shifted);
      ASSERT_THAT(before, Not(Eq(natural.front().glyphs.end())));
      ASSERT_THAT(after, Not(Eq(shifted.front().glyphs.end())));
      EXPECT_THAT(*after, AllOf(GlyphXPositionIs(DoubleEq(before->xPosition + shifts[index])),
                                GlyphRotateDegreesIs(DoubleEq(index * 10))));
    }
  }
}

TEST(TextEngineTest, BidiNormalControlsDoNotConsumePositionValuesOrProduceGlyphs) {
  Registry registry;
  FontManager fonts(registry);
  ASSERT_THAT(static_cast<bool>(LoadResvgFont(fonts, "Amiri-Regular.ttf", "Bidi Font")),
              testing::IsTrue());
  TextEngine engine(fonts, registry, std::make_unique<TextBackendFull>(fonts, registry));
  components::ComputedTextComponent text;
  auto span = MakeSpan("A\u2067مر\u2069B");
  span.rotateList = {0, 11, 22, 33};
  text.spans.push_back(std::move(span));
  auto params = MakeTextParams(32);
  params.fontFamilies = {RcString("Bidi Font")};
  const auto runs = engine.layout(text, params);
  ASSERT_THAT(runs, ElementsAre(RunGlyphsAre(SizeIs(4))));
  std::vector<std::pair<uint32_t, double>> rotations;
  for (const auto& glyph : runs.front().glyphs) {
    rotations.emplace_back(glyph.cluster, glyph.rotateDegrees);
  }
  std::sort(rotations.begin(), rotations.end());
  EXPECT_THAT(rotations, ElementsAre(std::pair(0u, 0.0), std::pair(4u, 11.0), std::pair(6u, 22.0),
                                     std::pair(11u, 33.0)));
}

TEST(TextEngineTest, BidiNormalDomIndicesKeepUtf16AliasesAndExcludeSourceControls) {
  ParseWarningSink warnings;
  auto parsed = parser::SVGParser::ParseSVG(
      "<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 200 200'>"
      "<text id='t' x='20 50 80 110 140' dx='0 1 2 3 4' y='80' "
      "font-family='Bidi Font' font-size='32' rotate='0 10 20 30 "
      "40'>A😀<tspan>مر</tspan><tspan>\u200f</tspan>B</text></svg>",
      warnings);
  ASSERT_THAT(parsed, ParseResultIs(_));
  auto document = std::move(parsed).result();
  const auto target = document.querySelector("#t");
  ASSERT_THAT(target, testing::Optional(_));
  Registry& registry = document.registry();
  FontManager fonts(registry);
  ASSERT_THAT(static_cast<bool>(LoadResvgFont(fonts, "Amiri-Regular.ttf", "Bidi Font")),
              testing::IsTrue());
  TextEngine engine(fonts, registry, std::make_unique<TextBackendFull>(fonts, registry));
  const auto handle = target->unsafeEntityHandle();
  engine.prepareForElement(handle, warnings);
  ASSERT_THAT(engine.ensureComputedTextGeometryComponent(handle).runs, Not(IsEmpty()));
  EXPECT_THAT(engine.getNumberOfChars(handle), Eq(6));
  EXPECT_THAT(engine.getStartPositionOfChar(handle, 1),
              Eq(engine.getStartPositionOfChar(handle, 2)));
  EXPECT_THAT(engine.getRotationOfChar(handle, 3), ::testing::Optional(DoubleEq(20)));
  EXPECT_THAT(engine.getRotationOfChar(handle, 4), ::testing::Optional(DoubleEq(30)));
  EXPECT_THAT(engine.getRotationOfChar(handle, 5), ::testing::Optional(DoubleEq(40)));
  EXPECT_THAT(
      engine.getStartPositionOfChar(handle, 3),
      testing::Optional(testing::Field(
          "x", &Vector2d::x, Gt(ValueOrTestFailure(engine.getEndPositionOfChar(handle, 3)).x))));
  EXPECT_THAT(engine.getEndPositionOfChar(handle, 3),
              testing::Optional(testing::Field("x", &Vector2d::x, DoubleEq(82))));
  EXPECT_THAT(engine.getStartPositionOfChar(handle, 5),
              testing::Optional(testing::Field("x", &Vector2d::x, DoubleEq(144))));
}

TEST(TextEngineTest, BidiNormalPreparedOrdinaryDomControlHasSupplementaryAliases) {
  ParseWarningSink warnings;
  auto parsed = parser::SVGParser::ParseSVG(
      "<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 200 200'>"
      "<text id='t' x='20 50 80 110 140' dx='0 1 2 3 4' y='80' "
      "font-family='Bidi Font' font-size='32' rotate='0 10 20 30 40'>"
      "A😀<tspan>BC</tspan><tspan></tspan>D</text></svg>",
      warnings);
  ASSERT_THAT(parsed, ParseResultIs(_));
  auto document = std::move(parsed).result();
  const auto target = document.querySelector("#t");
  ASSERT_THAT(target, testing::Optional(_));
  Registry& registry = document.registry();
  FontManager fonts(registry);
  ASSERT_THAT(static_cast<bool>(LoadResvgFont(fonts, "Amiri-Regular.ttf", "Bidi Font")),
              testing::IsTrue());
  TextEngine engine(fonts, registry, std::make_unique<TextBackendFull>(fonts, registry));
  const auto handle = target->unsafeEntityHandle();
  engine.prepareForElement(handle, warnings);
  ASSERT_THAT(engine.ensureComputedTextGeometryComponent(handle).runs, Not(IsEmpty()));
  EXPECT_THAT(engine.getNumberOfChars(handle), Eq(6));
  EXPECT_THAT(engine.getStartPositionOfChar(handle, 1),
              Eq(engine.getStartPositionOfChar(handle, 2)));
  EXPECT_THAT(engine.getRotationOfChar(handle, 3), ::testing::Optional(DoubleEq(20)));
  EXPECT_THAT(engine.getStartPositionOfChar(handle, 3),
              testing::Optional(testing::Field("x", &Vector2d::x, DoubleEq(82))));
  EXPECT_THAT(engine.getStartPositionOfChar(handle, 5),
              testing::Optional(testing::Field("x", &Vector2d::x, DoubleEq(144))));
}

TEST(TextEngineTest, BidiNormalResourceRefusalCannotReturnAnAdmittedPrefix) {
  Registry registry;
  components::DocumentResourceFamilyBudget::Limits limits;
  limits.geometryBytes = 1024;
  auto family = std::make_shared<components::DocumentResourceFamilyBudget>(limits);
  registry.ctx().emplace<components::DocumentResourceFamilyContext>().budget = family;
  FontManager fonts(registry);
  ASSERT_THAT(static_cast<bool>(LoadResvgFont(fonts, "Amiri-Regular.ttf", "Bidi Font")),
              testing::IsTrue());
  TextEngine engine(fonts, registry, std::make_unique<TextBackendFull>(fonts, registry));
  components::ComputedTextComponent text;
  text.spans.push_back(MakeSpan("prefix "));
  auto tail = MakeSpan("مر");
  tail.startsNewChunk = false;
  text.spans.push_back(std::move(tail));
  auto params = MakeTextParams(32);
  params.fontFamilies = {RcString("Bidi Font")};
  EXPECT_THAT(engine.layout(text, params), IsEmpty());
  EXPECT_THAT(family->securityStats().rejected, testing::IsTrue());
}

TEST(TextEngineTest, BidiNormalMalformedUtf8UsesTheLayoutDecoderAndOriginalByteClusters) {
  Registry registry;
  FontManager fonts(registry);
  ASSERT_THAT(static_cast<bool>(LoadResvgFont(fonts, "Amiri-Regular.ttf", "Bidi Font")),
              testing::IsTrue());
  const auto runs = LayOutNormalBidi(registry, fonts, "A\xffمر", true);
  ASSERT_THAT(runs, ElementsAre(RunGlyphsAre(SizeIs(4))));
  std::vector<uint32_t> source;
  for (const auto& glyph : runs.front().glyphs) {
    source.push_back(glyph.cluster);
  }
  std::sort(source.begin(), source.end());
  EXPECT_THAT(source, ElementsAre(0u, 1u, 2u, 4u));
}

TEST(TextEngineTest, BidiNormalInlineSizeKeepsTheExistingSimpleShapingScope) {
  Registry registry;
  FontManager fonts(registry);
  ASSERT_THAT(static_cast<bool>(LoadResvgFont(fonts, "Amiri-Regular.ttf", "Bidi Font")),
              testing::IsTrue());
  TextEngine engine(fonts, registry, std::make_unique<TextBackendSimple>(fonts, registry));
  components::ComputedTextComponent text;
  text.spans.push_back(MakeSpan("ab مر."));
  auto params = MakeTextParams(32);
  params.fontFamilies = {RcString("Bidi Font")};
  params.inlineSizePx = 1000;
  EXPECT_THAT(VisualClusters(engine.layout(text, params)), ElementsAre(0u, 1u, 2u, 3u, 5u, 7u));
}

TEST(TextEngineTest, BidiNormalExcludedScopesKeepControlsOutOfPositionListIndices) {
  Registry registry;
  FontManager fonts(registry);
  ASSERT_THAT(static_cast<bool>(LoadResvgFont(fonts, "Amiri-Regular.ttf", "Bidi Font")),
              testing::IsTrue());
  TextEngine engine(fonts, registry, std::make_unique<TextBackendSimple>(fonts, registry));
  for (int scope = 0; scope < 3; ++scope) {
    SCOPED_TRACE(scope);
    const auto layout = [&](std::string_view source) {
      components::ComputedTextComponent text;
      auto span = MakeSpan(std::string(source));
      span.xList = {Lengthd(20), Lengthd(50), Lengthd(80)};
      span.dxList = {Lengthd(0), Lengthd(1), Lengthd(2)};
      span.rotateList = {0, 10, 20};
      if (scope == 2) {
        span.pathSpline = PathBuilder().moveTo({0, 80}).lineTo({300, 80}).build();
        span.textPathSourceEntity = Entity{1};
      }
      text.spans.push_back(std::move(span));
      auto params = MakeTextParams(24);
      params.fontFamilies = {RcString("Bidi Font")};
      if (scope == 0) {
        params.inlineSizePx = 1000;
      }
      if (scope == 1) {
        params.writingMode = WritingMode::VerticalRl;
      }
      std::vector<std::tuple<int, double, double, double>> result;
      for (const auto& run : engine.layout(text, params)) {
        for (const auto& glyph : run.glyphs) {
          result.emplace_back(glyph.glyphIndex, glyph.xPosition, glyph.yPosition,
                              glyph.rotateDegrees);
        }
      }
      return result;
    };
    const auto ordinary = layout("A😀B");
    ASSERT_THAT(ordinary, SizeIs(3));
    EXPECT_THAT(layout("A😀\u200eB"), testing::ContainerEq(ordinary));
  }
}

TEST(TextEngineTest, ArabicTextPathWithDyOrdersRunsVisuallyAndAppliesDyLogically) {
  Registry registry;
  FontManager fonts(registry);
  ASSERT_THAT(static_cast<bool>(LoadResvgFont(fonts, "Amiri-Regular.ttf", "Amiri")),
              testing::IsTrue());
  const Path path = PathBuilder().moveTo({20.0, 100.0}).lineTo({180.0, 100.0}).build();
  const Entity pathOwner = registry.create();

  const auto makeSplitText = [&]() {
    components::ComputedTextComponent text;
    auto first = MakeSpan("مف");
    first.pathSpline = path;
    first.textPathSourceEntity = pathOwner;
    text.spans.push_back(std::move(first));

    auto second = MakeSpan("تاح");
    second.startsNewChunk = false;
    second.pathSpline = path;
    second.textPathSourceEntity = pathOwner;
    second.dyList = {Lengthd(40.0, Lengthd::Unit::None)};
    text.spans.push_back(std::move(second));
    return text;
  };

  auto params = MakeTextParams(32.0);
  params.fontFamilies = {RcString("Amiri")};

  const auto verifyBackend = [&](std::unique_ptr<TextBackend> backend, const char* label,
                                 bool checkJoinedGlyphs) {
    SCOPED_TRACE(label);
    TextEngine engine(fonts, registry, std::move(backend));
    const auto runs = engine.layout(makeSplitText(), params);
    ASSERT_THAT(runs, ElementsAre(RunGlyphsAre(testing::Not(IsEmpty())),
                                  RunGlyphsAre(testing::Not(IsEmpty()))));

    EXPECT_THAT(runs[0].glyphs, testing::Each(GlyphYPositionIs(DoubleNear(100.0, 1e-6))));
    EXPECT_THAT(runs[1].glyphs, testing::Each(GlyphYPositionIs(DoubleNear(140.0, 1e-6))));

    double firstMinX = std::numeric_limits<double>::infinity();
    for (const auto& glyph : runs[0].glyphs) {
      firstMinX = std::min(firstMinX, glyph.xPosition);
    }
    double secondMaxX = -std::numeric_limits<double>::infinity();
    for (const auto& glyph : runs[1].glyphs) {
      secondMaxX = std::max(secondMaxX, glyph.xPosition);
    }
    // RTL visual order places "تاح" to the left of "مف" along M 20 100 H 180.
    EXPECT_LT(secondMaxX, firstMinX);

    if (checkJoinedGlyphs) {
      components::ComputedTextComponent unsplit;
      auto whole = MakeSpan("مفتاح");
      whole.pathSpline = path;
      whole.textPathSourceEntity = pathOwner;
      unsplit.spans.push_back(std::move(whole));
      const auto wholeRuns = engine.layout(unsplit, params);
      ASSERT_THAT(wholeRuns, ElementsAre(RunGlyphsAre(testing::Not(IsEmpty()))));

      std::vector<int> splitGlyphs;
      for (const auto& glyph : runs[1].glyphs) {
        splitGlyphs.push_back(glyph.glyphIndex);
      }
      for (const auto& glyph : runs[0].glyphs) {
        splitGlyphs.push_back(glyph.glyphIndex);
      }
      std::vector<int> wholeGlyphs;
      for (const auto& glyph : wholeRuns[0].glyphs) {
        wholeGlyphs.push_back(glyph.glyphIndex);
      }
      EXPECT_THAT(splitGlyphs, testing::ContainerEq(wholeGlyphs));
    }
  };

  verifyBackend(std::make_unique<TextBackendSimple>(fonts, registry), "simple", false);
  verifyBackend(std::make_unique<TextBackendFull>(fonts, registry), "full", true);
}

TEST(TextEngineTest, HorizontalBidiTextPathIgnoresInnerTspanYForParagraphAndShaping) {
  Registry registry;
  FontManager fonts(registry);
  ASSERT_THAT(static_cast<bool>(LoadResvgFont(fonts, "Amiri-Regular.ttf", "Amiri")),
              testing::IsTrue());
  const Path path = PathBuilder().moveTo({20.0, 100.0}).lineTo({180.0, 100.0}).build();
  const Entity pathOwner = registry.create();

  components::ComputedTextComponent split;
  auto first = MakeSpan("مف");
  first.pathSpline = path;
  first.textPathSourceEntity = pathOwner;
  split.spans.push_back(std::move(first));

  auto second = MakeSpan("تاح");
  second.startsNewChunk = false;
  second.pathSpline = path;
  second.textPathSourceEntity = pathOwner;
  second.yList = {Lengthd(50.0, Lengthd::Unit::None)};
  split.spans.push_back(std::move(second));

  components::ComputedTextComponent unsplit;
  auto whole = MakeSpan("مفتاح");
  whole.pathSpline = path;
  whole.textPathSourceEntity = pathOwner;
  unsplit.spans.push_back(std::move(whole));

  auto params = MakeTextParams(32.0);
  params.fontFamilies = {RcString("Amiri")};

  TextEngine engine(fonts, registry, std::make_unique<TextBackendFull>(fonts, registry));
  const auto runs = engine.layout(split, params);
  ASSERT_THAT(runs, ElementsAre(RunGlyphsAre(testing::Not(IsEmpty())),
                                RunGlyphsAre(testing::Not(IsEmpty()))));

  EXPECT_THAT(runs[0].glyphs, testing::Each(GlyphYPositionIs(DoubleNear(100.0, 1e-6))));
  EXPECT_THAT(runs[1].glyphs, testing::Each(GlyphYPositionIs(DoubleNear(100.0, 1e-6))));

  double firstMinX = std::numeric_limits<double>::infinity();
  for (const auto& glyph : runs[0].glyphs) {
    firstMinX = std::min(firstMinX, glyph.xPosition);
  }
  double secondMaxX = -std::numeric_limits<double>::infinity();
  for (const auto& glyph : runs[1].glyphs) {
    secondMaxX = std::max(secondMaxX, glyph.xPosition);
  }
  EXPECT_LT(secondMaxX, firstMinX);

  const auto wholeRuns = engine.layout(unsplit, params);
  ASSERT_THAT(wholeRuns, ElementsAre(RunGlyphsAre(testing::Not(IsEmpty()))));
  std::vector<int> splitGlyphs;
  for (const auto& glyph : runs[1].glyphs) {
    splitGlyphs.push_back(glyph.glyphIndex);
  }
  for (const auto& glyph : runs[0].glyphs) {
    splitGlyphs.push_back(glyph.glyphIndex);
  }
  std::vector<int> wholeGlyphs;
  for (const auto& glyph : wholeRuns[0].glyphs) {
    wholeGlyphs.push_back(glyph.glyphIndex);
  }
  EXPECT_THAT(splitGlyphs, testing::ContainerEq(wholeGlyphs));
}

MATCHER(GlyphSnapshotMatches,
        "matches expected glyph index, fallback face, position, and advance") {
  const auto& [actual, expected] = arg;
  return testing::ExplainMatchResult(
      testing::FieldsAre(testing::Eq(std::get<0>(expected)), testing::Eq(std::get<1>(expected)),
                         DoubleNear(std::get<2>(expected), 1e-6),
                         DoubleNear(std::get<3>(expected), 1e-6),
                         DoubleNear(std::get<4>(expected), 1e-6)),
      actual, result_listener);
}

TEST(TextEngineTest, DevanagariConjunctSplitAcrossTspansShapesIdenticallyToUnsplit) {
  Registry registry;
  FontManager fonts(registry);
  const FontHandle devanagariFace =
      LoadResvgFont(fonts, "NotoSansDevanagari-Regular.ttf", "Noto Sans Devanagari");
  ASSERT_THAT(static_cast<bool>(devanagariFace), testing::IsTrue());
  ASSERT_THAT(static_cast<bool>(LoadResvgFont(fonts, "NotoSans-Regular.ttf", "Noto Sans")),
              testing::IsTrue());

  // "नमस्ते" = U+0928 U+092E U+0938 U+094D U+0924 U+0947.
  const std::string kNamaste = "\u0928\u092E\u0938\u094D\u0924\u0947";
  const std::vector<std::pair<const char*, std::vector<std::string>>> kSplits = {
      {"before-virama", {"\u0928\u092E\u0938", "\u094D\u0924\u0947"}},
      {"after-virama", {"\u0928\u092E\u0938\u094D", "\u0924\u0947"}},
      {"before-matra", {"\u0928\u092E\u0938\u094D\u0924", "\u0947"}},
      {"every-codepoint", {"\u0928", "\u092E", "\u0938", "\u094D", "\u0924", "\u0947"}},
      {"middle-consonant", {"\u0928\u092E", "\u0938", "\u094D\u0924\u0947"}},
  };

  using GlyphSnapshot = std::tuple<int, FontHandle, double, double, double>;
  const auto collectGlyphs = [](const std::vector<TextRun>& runs) {
    std::vector<GlyphSnapshot> result;
    for (const auto& run : runs) {
      for (const auto& glyph : run.glyphs) {
        result.emplace_back(glyph.glyphIndex, glyph.font, glyph.xPosition, glyph.yPosition,
                            glyph.xAdvance);
      }
    }
    return result;
  };

  for (const auto& [families, expectFallbackFace] :
       std::vector<std::pair<SmallVector<RcString, 1>, bool>>{
           {{RcString("Noto Sans Devanagari")}, false},
           {{RcString("Noto Sans"), RcString("Noto Sans Devanagari")}, true}}) {
    SCOPED_TRACE(families.front().str());
    auto params = MakeTextParams(32.0);
    params.fontFamilies = families;

    TextEngine engine(fonts, registry, std::make_unique<TextBackendFull>(fonts, registry));
    components::ComputedTextComponent unsplit;
    unsplit.spans.push_back(MakeSpan(kNamaste));
    const auto expected = collectGlyphs(engine.layout(unsplit, params));
    ASSERT_THAT(expected, testing::Not(IsEmpty()));
    if (expectFallbackFace) {
      EXPECT_THAT(expected,
                  testing::Each(testing::FieldsAre(testing::_, testing::Eq(devanagariFace),
                                                   testing::_, testing::_, testing::_)));
    }

    for (const auto& [label, parts] : kSplits) {
      SCOPED_TRACE(label);
      components::ComputedTextComponent split;
      for (size_t i = 0; i < parts.size(); ++i) {
        auto span = MakeSpan(parts[i]);
        span.startsNewChunk = (i == 0);
        split.spans.push_back(std::move(span));
      }
      const auto actual = collectGlyphs(engine.layout(split, params));
      EXPECT_THAT(actual, testing::Pointwise(GlyphSnapshotMatches(), expected));
    }
  }
}

TEST(TextEngineTest, IncompatibleAdjacentTspansDoNotLigateAcrossBoundary) {
  Registry registry;
  FontManager fonts(registry);
  ASSERT_THAT(static_cast<bool>(LoadResvgFont(fonts, "Amiri-Regular.ttf", "Amiri")),
              testing::IsTrue());

  auto params = MakeTextParams(32.0);
  params.fontFamilies = {RcString("Amiri")};
  TextEngine engine(fonts, registry, std::make_unique<TextBackendFull>(fonts, registry));

  // Verify Amiri forms an "fi" ligature both unsplit and across compatible tspans.
  {
    components::ComputedTextComponent unsplit;
    unsplit.spans.push_back(MakeSpan("fi"));
    const auto runs = engine.layout(unsplit, params);
    ASSERT_THAT(runs, ElementsAre(RunGlyphsAre(SizeIs(1))));
  }
  {
    components::ComputedTextComponent compatible;
    compatible.spans.push_back(MakeSpan("f"));
    auto second = MakeSpan("i");
    second.startsNewChunk = false;
    compatible.spans.push_back(std::move(second));
    const auto runs = engine.layout(compatible, params);
    ASSERT_THAT(runs, ElementsAre(RunGlyphsAre(SizeIs(1)), RunGlyphsAre(IsEmpty())));
  }

  const auto makePair = []() {
    components::ComputedTextComponent text;
    text.spans.push_back(MakeSpan("f"));
    auto second = MakeSpan("i");
    second.startsNewChunk = false;
    text.spans.push_back(std::move(second));
    return text;
  };

  // Differing baseline-shift must not ligate across spans and must raise the superscript.
  {
    SCOPED_TRACE("baseline-shift=super");
    auto text = makePair();
    text.spans[1].baselineShiftKeyword =
        components::ComputedTextComponent::TextSpan::BaselineShiftKeyword::Super;
    const auto runs = engine.layout(text, params);
    ASSERT_THAT(runs, ElementsAre(RunGlyphsAre(SizeIs(1)), RunGlyphsAre(SizeIs(1))));
    EXPECT_LT(runs[1].glyphs[0].yPosition, runs[0].glyphs[0].yPosition);
  }

  // Differing alignment-baseline must not ligate across spans.
  {
    SCOPED_TRACE("alignment-baseline=hanging");
    auto text = makePair();
    text.spans[1].alignmentBaseline = DominantBaseline::Hanging;
    const auto runs = engine.layout(text, params);
    EXPECT_THAT(runs, ElementsAre(RunGlyphsAre(SizeIs(1)), RunGlyphsAre(SizeIs(1))));
  }

  // Per-span textLength on either span must not ligate across spans.
  {
    SCOPED_TRACE("second-textLength");
    auto text = makePair();
    text.spans[1].textLength = Lengthd(50.0, Lengthd::Unit::None);
    const auto runs = engine.layout(text, params);
    EXPECT_THAT(runs, ElementsAre(RunGlyphsAre(SizeIs(1)), RunGlyphsAre(SizeIs(1))));
  }
  {
    SCOPED_TRACE("first-textLength");
    auto text = makePair();
    text.spans[0].textLength = Lengthd(50.0, Lengthd::Unit::None);
    const auto runs = engine.layout(text, params);
    EXPECT_THAT(runs, ElementsAre(RunGlyphsAre(SizeIs(1)), RunGlyphsAre(SizeIs(1))));
  }

  // Explicit x on the second span must not ligate across spans.
  {
    SCOPED_TRACE("explicit-x");
    auto text = makePair();
    text.spans[1].xList = {Lengthd(40.0, Lengthd::Unit::None)};
    const auto runs = engine.layout(text, params);
    ASSERT_THAT(runs, ElementsAre(RunGlyphsAre(SizeIs(1)), RunGlyphsAre(SizeIs(1))));
    EXPECT_THAT(runs[1].glyphs[0], GlyphXPositionIs(DoubleNear(40.0, 1e-6)));
  }

  // Visibility boundaries must not ligate across spans.
  {
    SCOPED_TRACE("second-visibility-hidden");
    auto text = makePair();
    text.spans[1].visibility = Visibility::Hidden;
    const auto runs = engine.layout(text, params);
    EXPECT_THAT(runs, ElementsAre(RunGlyphsAre(SizeIs(1)), RunGlyphsAre(SizeIs(1))));
  }
  {
    SCOPED_TRACE("first-visibility-hidden");
    auto text = makePair();
    text.spans[0].visibility = Visibility::Hidden;
    const auto runs = engine.layout(text, params);
    EXPECT_THAT(runs, ElementsAre(RunGlyphsAre(SizeIs(1)), RunGlyphsAre(SizeIs(1))));
  }

  // Paint and opacity boundaries must not ligate across spans.
  {
    SCOPED_TRACE("second-opacity-zero");
    auto text = makePair();
    text.spans[1].opacity = 0.0;
    const auto runs = engine.layout(text, params);
    EXPECT_THAT(runs, ElementsAre(RunGlyphsAre(SizeIs(1)), RunGlyphsAre(SizeIs(1))));
  }
  {
    SCOPED_TRACE("differing-fill");
    auto text = makePair();
    text.spans[0].resolvedFill = PaintServer::Solid(css::Color(css::RGBA(0, 0, 0, 255)));
    text.spans[0].hasComputedPaint = true;
    text.spans[1].resolvedFill = PaintServer::Solid(css::Color(css::RGBA(255, 0, 0, 255)));
    text.spans[1].hasComputedPaint = true;
    const auto runs = engine.layout(text, params);
    EXPECT_THAT(runs, ElementsAre(RunGlyphsAre(SizeIs(1)), RunGlyphsAre(SizeIs(1))));
  }

  // Rotation and relative shift boundaries must not ligate across spans.
  {
    SCOPED_TRACE("second-rotate-90");
    auto text = makePair();
    text.spans[1].rotateList = {90.0};
    const auto runs = engine.layout(text, params);
    ASSERT_THAT(runs, ElementsAre(RunGlyphsAre(SizeIs(1)), RunGlyphsAre(SizeIs(1))));
    EXPECT_THAT(runs[1].glyphs[0], GlyphRotateDegreesIs(DoubleNear(90.0, 1e-6)));
  }
  {
    SCOPED_TRACE("second-dx");
    auto text = makePair();
    text.spans[1].dxList = {Lengthd(10.0, Lengthd::Unit::None)};
    const auto runs = engine.layout(text, params);
    EXPECT_THAT(runs, ElementsAre(RunGlyphsAre(SizeIs(1)), RunGlyphsAre(SizeIs(1))));
  }

  // Differing text-decoration origins (e.g., thickness or style) must not ligate across spans.
  {
    SCOPED_TRACE("differing-decoration-thickness");
    auto text = makePair();
    text.spans[0].textDecoration = TextDecoration::Underline;
    text.spans[1].textDecoration = TextDecoration::Underline;
    const auto budget = std::make_shared<components::DocumentResourceFamilyBudget>();
    components::TextDecorationOrigin originA;
    originA.lines = TextDecoration::Underline;
    originA.thickness = {TextDecorationThickness::Kind::Length, Lengthd(1.0, Lengthd::Unit::Px)};
    components::TextDecorationOrigin originB = originA;
    originB.thickness = {TextDecorationThickness::Kind::Length, Lengthd(4.0, Lengthd::Unit::Px)};
    text.spans[0].decorations = components::TextDecorationData::Create(
        budget, std::span<const components::TextDecorationOrigin>(&originA, 1));
    text.spans[1].decorations = components::TextDecorationData::Create(
        budget, std::span<const components::TextDecorationOrigin>(&originB, 1));
    const auto runs = engine.layout(text, params);
    EXPECT_THAT(runs, ElementsAre(RunGlyphsAre(SizeIs(1)), RunGlyphsAre(SizeIs(1))));
  }

  // Ancestor textLength scope on a nested tspan must not be bypassed by cross-span ligation.
  {
    SCOPED_TRACE("nested-ancestor-textLength");
    ParseWarningSink warnings;
    auto parsed = parser::SVGParser::ParseSVG(
        R"svg(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 100"><text id="t" x="20" y="60" font-family="Amiri" font-size="32">f<tspan textLength="50" lengthAdjust="spacingAndGlyphs"><tspan id="inner">i</tspan></tspan></text></svg>)svg",
        warnings);
    ASSERT_THAT(parsed, NoParseError());
    auto doc = std::move(parsed).result();
    Registry& docRegistry = doc.registry();
    FontManager docFonts(docRegistry);
    ASSERT_THAT(static_cast<bool>(LoadResvgFont(docFonts, "Amiri-Regular.ttf", "Amiri")),
                testing::IsTrue());
    TextEngine docEngine(docFonts, docRegistry,
                         std::make_unique<TextBackendFull>(docFonts, docRegistry));
    const auto textEl = doc.querySelector("#t");
    const auto innerEl = doc.querySelector("#inner");
    ASSERT_THAT(textEl, testing::Optional(_));
    ASSERT_THAT(innerEl, testing::Optional(_));
    const EntityHandle textHandle = textEl->unsafeEntityHandle();
    const EntityHandle innerHandle = innerEl->unsafeEntityHandle();
    docEngine.prepareForElement(textHandle, warnings);
    const auto& geom = docEngine.ensureComputedTextGeometryComponent(textHandle);
    ASSERT_THAT(geom.runs, ElementsAre(RunGlyphsAre(SizeIs(1)), RunGlyphsAre(IsEmpty()),
                                       RunGlyphsAre(SizeIs(1))));
    EXPECT_GT(geom.runs[2].glyphs[0].stretchScaleX, 1.0);
    EXPECT_THAT(docEngine.getSubStringLength(innerHandle, 0, 1),
                testing::Optional(testing::Gt(20.0)));
  }
}

TEST(TextEngineTest, DifferentScriptAdjacentTspansDoNotDegradeTrailingConjunct) {
  Registry registry;
  FontManager fonts(registry);
  ASSERT_THAT(static_cast<bool>(
                  LoadResvgFont(fonts, "NotoSansDevanagari-Regular.ttf", "Noto Sans Devanagari")),
              testing::IsTrue());

  auto params = MakeTextParams(32.0);
  params.fontFamilies = {RcString("Noto Sans Devanagari")};
  TextEngine engine(fonts, registry, std::make_unique<TextBackendFull>(fonts, registry));

  // "नमस्ते" = U+0928 U+092E U+0938 U+094D U+0924 U+0947.
  const std::string kNamaste = "\u0928\u092E\u0938\u094D\u0924\u0947";
  components::ComputedTextComponent standalone;
  standalone.spans.push_back(MakeSpan(kNamaste));
  const auto standaloneRuns = engine.layout(standalone, params);
  ASSERT_THAT(standaloneRuns, ElementsAre(RunGlyphsAre(testing::Not(IsEmpty()))));
  std::vector<int> expectedGlyphs;
  for (const auto& glyph : standaloneRuns[0].glyphs) {
    expectedGlyphs.push_back(glyph.glyphIndex);
  }

  // Leading Latin "A" in span 0 must not force Latin script onto Devanagari span 1.
  components::ComputedTextComponent mixed;
  mixed.spans.push_back(MakeSpan("A"));
  auto devanagari = MakeSpan(kNamaste);
  devanagari.startsNewChunk = false;
  mixed.spans.push_back(std::move(devanagari));
  const auto mixedRuns = engine.layout(mixed, params);
  ASSERT_THAT(mixedRuns,
              ElementsAre(RunGlyphsAre(SizeIs(1)), RunGlyphsAre(testing::Not(IsEmpty()))));
  std::vector<int> actualGlyphs;
  for (const auto& glyph : mixedRuns[1].glyphs) {
    actualGlyphs.push_back(glyph.glyphIndex);
  }
  EXPECT_THAT(actualGlyphs, testing::ContainerEq(expectedGlyphs));
}

TEST(TextEngineTest, CrossSpanShapedTspanPreservesDomCharacterGeometryApis) {
  const auto compareDomGeometry = [](const std::string& fontFile, const std::string& fontFamily,
                                     std::string_view unsplitSvg, std::string_view splitSvg,
                                     std::size_t expectedChars, std::string_view tspanSelector,
                                     std::size_t tspanCharOffset) {
    ParseWarningSink warnings;
    auto parsedUnsplit = parser::SVGParser::ParseSVG(unsplitSvg, warnings);
    ASSERT_THAT(parsedUnsplit, NoParseError());
    auto docUnsplit = std::move(parsedUnsplit).result();
    Registry& regUnsplit = docUnsplit.registry();
    FontManager fontsUnsplit(regUnsplit);
    ASSERT_THAT(static_cast<bool>(LoadResvgFont(fontsUnsplit, fontFile, fontFamily)),
                testing::IsTrue());
    TextEngine engineUnsplit(fontsUnsplit, regUnsplit,
                             std::make_unique<TextBackendFull>(fontsUnsplit, regUnsplit));
    const auto unsplitEl = docUnsplit.querySelector("#t");
    ASSERT_THAT(unsplitEl, testing::Optional(_));
    const EntityHandle unsplitHandle = unsplitEl->unsafeEntityHandle();
    engineUnsplit.prepareForElement(unsplitHandle, warnings);

    auto parsedSplit = parser::SVGParser::ParseSVG(splitSvg, warnings);
    ASSERT_THAT(parsedSplit, NoParseError());
    auto docSplit = std::move(parsedSplit).result();
    Registry& regSplit = docSplit.registry();
    FontManager fontsSplit(regSplit);
    ASSERT_THAT(static_cast<bool>(LoadResvgFont(fontsSplit, fontFile, fontFamily)),
                testing::IsTrue());
    TextEngine engineSplit(fontsSplit, regSplit,
                           std::make_unique<TextBackendFull>(fontsSplit, regSplit));
    const auto splitEl = docSplit.querySelector("#t");
    ASSERT_THAT(splitEl, testing::Optional(_));
    const EntityHandle splitHandle = splitEl->unsafeEntityHandle();
    engineSplit.prepareForElement(splitHandle, warnings);

    ASSERT_THAT(engineUnsplit.getNumberOfChars(unsplitHandle), Eq(expectedChars));
    ASSERT_THAT(engineSplit.getNumberOfChars(splitHandle), Eq(expectedChars));

    for (std::size_t i = 0; i < expectedChars; ++i) {
      SCOPED_TRACE(i);
      const Vector2d expectedStart =
          ValueOrTestFailure(engineUnsplit.getStartPositionOfChar(unsplitHandle, i));
      const Vector2d expectedEnd =
          ValueOrTestFailure(engineUnsplit.getEndPositionOfChar(unsplitHandle, i));
      const Box2d expectedExtent =
          ValueOrTestFailure(engineUnsplit.getExtentOfChar(unsplitHandle, i));
      ASSERT_THAT(expectedExtent.isEmpty(), testing::IsFalse());

      const Vector2d actualStart =
          ValueOrTestFailure(engineSplit.getStartPositionOfChar(splitHandle, i));
      const Vector2d actualEnd =
          ValueOrTestFailure(engineSplit.getEndPositionOfChar(splitHandle, i));
      const Box2d actualExtent = ValueOrTestFailure(engineSplit.getExtentOfChar(splitHandle, i));
      EXPECT_NEAR(actualStart.x, expectedStart.x, 1e-6);
      EXPECT_NEAR(actualStart.y, expectedStart.y, 1e-6);
      EXPECT_NEAR(actualEnd.x, expectedEnd.x, 1e-6);
      EXPECT_NEAR(actualEnd.y, expectedEnd.y, 1e-6);
      EXPECT_NEAR(actualExtent.topLeft.x, expectedExtent.topLeft.x, 1e-6);
      EXPECT_NEAR(actualExtent.topLeft.y, expectedExtent.topLeft.y, 1e-6);
      EXPECT_NEAR(actualExtent.bottomRight.x, expectedExtent.bottomRight.x, 1e-6);
      EXPECT_NEAR(actualExtent.bottomRight.y, expectedExtent.bottomRight.y, 1e-6);
    }

    EXPECT_THAT(
        engineSplit.getSubStringLength(splitHandle, 0, expectedChars),
        testing::Optional(testing::DoubleNear(
            ValueOrTestFailure(engineUnsplit.getSubStringLength(unsplitHandle, 0, expectedChars)),
            1e-6)));

    const auto tspanEl = docSplit.querySelector(tspanSelector);
    ASSERT_THAT(tspanEl, testing::Optional(_));
    const EntityHandle tspanHandle = tspanEl->unsafeEntityHandle();
    EXPECT_THAT(engineSplit.getStartPositionOfChar(tspanHandle, 0),
                Eq(engineSplit.getStartPositionOfChar(splitHandle, tspanCharOffset)));
    EXPECT_THAT(engineSplit.getExtentOfChar(tspanHandle, 0),
                Eq(engineSplit.getExtentOfChar(splitHandle, tspanCharOffset)));
    EXPECT_THAT(engineSplit.computedObjectBoundingBox(tspanHandle).isEmpty(), testing::IsFalse());
  };

  {
    SCOPED_TRACE("amiri-fi-ligature");
    compareDomGeometry(
        "Amiri-Regular.ttf", "Amiri",
        R"svg(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 100"><text id="t" x="20" y="60" font-family="Amiri" font-size="32">fi</text></svg>)svg",
        R"svg(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 100"><text id="t" x="20" y="60" font-family="Amiri" font-size="32">f<tspan id="s">i</tspan></text></svg>)svg",
        2, "#s", 1);
  }
  {
    SCOPED_TRACE("devanagari-namaste-multi-tspan");
    compareDomGeometry(
        "NotoSansDevanagari-Regular.ttf", "Noto Sans Devanagari",
        R"svg(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 100"><text id="t" x="20" y="60" font-family="Noto Sans Devanagari" font-size="32">&#x0928;&#x092E;&#x0938;&#x094D;&#x0924;&#x0947;</text></svg>)svg",
        R"svg(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 100"><text id="t" x="20" y="60" font-family="Noto Sans Devanagari" font-size="32">&#x0928;&#x092E;&#x0938;<tspan id="s1">&#x094D;</tspan><tspan id="s2">&#x0924;&#x0947;</tspan></text></svg>)svg",
        6, "#s2", 4);
  }
}

TEST(TextEngineTest, ArabicTextPathWithPerCharacterDyListAppliesDyInLogicalOrder) {
  Registry registry;
  FontManager fonts(registry);
  ASSERT_THAT(static_cast<bool>(LoadResvgFont(fonts, "Amiri-Regular.ttf", "Amiri")),
              testing::IsTrue());
  const Path path = PathBuilder().moveTo({20.0, 100.0}).lineTo({180.0, 100.0}).build();
  const Entity pathOwner = registry.create();

  components::ComputedTextComponent text;
  auto span = MakeSpan("مفتاح");
  span.pathSpline = path;
  span.textPathSourceEntity = pathOwner;
  span.dyList = {Lengthd(0.0), Lengthd(10.0), Lengthd(20.0), Lengthd(30.0), Lengthd(40.0)};
  text.spans.push_back(std::move(span));

  auto params = MakeTextParams(32.0);
  params.fontFamilies = {RcString("Amiri")};

  for (const bool useFull : {false, true}) {
    SCOPED_TRACE(useFull ? "full" : "simple");
    std::unique_ptr<TextBackend> backend =
        useFull
            ? std::unique_ptr<TextBackend>(std::make_unique<TextBackendFull>(fonts, registry))
            : std::unique_ptr<TextBackend>(std::make_unique<TextBackendSimple>(fonts, registry));
    TextEngine engine(fonts, registry, std::move(backend));
    const auto runs = engine.layout(text, params);
    ASSERT_THAT(runs, ElementsAre(RunGlyphsAre(SizeIs(5))));
    // Sort glyphs left-to-right (visual order) along M 20 100 H 180:
    // ح (logical 4, dy=100), ا (3, dy=60), ت (2, dy=30), ف (1, dy=10), م (0, dy=0).
    std::vector<TextGlyph> visual = runs[0].glyphs;
    std::sort(visual.begin(), visual.end(),
              [](const TextGlyph& a, const TextGlyph& b) { return a.xPosition < b.xPosition; });
    EXPECT_THAT(visual, ElementsAre(GlyphYPositionIs(DoubleNear(200.0, 1e-6)),
                                    GlyphYPositionIs(DoubleNear(160.0, 1e-6)),
                                    GlyphYPositionIs(DoubleNear(130.0, 1e-6)),
                                    GlyphYPositionIs(DoubleNear(110.0, 1e-6)),
                                    GlyphYPositionIs(DoubleNear(100.0, 1e-6))));
  }
}

std::vector<TextGlyph> LayoutFullWidthControlFixture(TextEngine& engine, const std::string& value,
                                                     bool vertical) {
  components::ComputedTextComponent text;
  auto span = MakeSpan(value);
  span.textTransform = TextTransform::FullWidth;
  span.xList = {Lengthd(20)};
  span.yList = {Lengthd(80)};
  span.dxList = {Lengthd(0), Lengthd(1), Lengthd(2)};
  span.rotateList = {0, 10, 20};
  span.overflowWrap = OverflowWrap::Anywhere;
  text.spans.push_back(std::move(span));
  auto params = MakeTextParams(24);
  params.fontFamilies = {RcString("Bidi Font")};
  params.fontKerning = FontKerning::None;
  if (vertical) {
    params.writingMode = WritingMode::VerticalRl;
  } else {
    params.inlineSizePx = 32;
  }
  std::vector<TextGlyph> glyphs;
  for (const auto& run : engine.layout(text, params)) {
    glyphs.insert(glyphs.end(), run.glyphs.begin(), run.glyphs.end());
  }
  return glyphs;
}

void CheckFullWidthControlSourceClusters(bool vertical) {
  Registry registry;
  FontManager fonts(registry);
  ASSERT_THAT(LoadResvgFont(fonts, "MPLUS1p-Regular.ttf", "Bidi Font"), Not(Eq(FontHandle{})));
  struct SourceCase {
    std::string ordinary;
    std::string controlled;
    std::vector<uint32_t> clusters;
  };
  const std::vector<SourceCase> cases = {
      {"AB", "A\u200eB", {0u, 4u}},
      {"A\U0001f600B", "A\U0001f600\u200e\u200fB", {0u, 1u, 11u}},
  };
  for (bool full : {false, true}) {
    SCOPED_TRACE(full);
    std::unique_ptr<TextBackend> backend;
    if (full) {
      backend = std::make_unique<TextBackendFull>(fonts, registry);
    } else {
      backend = std::make_unique<TextBackendSimple>(fonts, registry);
    }
    TextEngine engine(fonts, registry, std::move(backend));
    for (const auto& source : cases) {
      SCOPED_TRACE(source.controlled);
      const auto ordinary = LayoutFullWidthControlFixture(engine, source.ordinary, vertical);
      ASSERT_THAT(ordinary, SizeIs(source.clusters.size()));
      ASSERT_THAT(ordinary.front().glyphIndex, Gt(0));
      ASSERT_THAT(ordinary.back().glyphIndex, Gt(0));
      EXPECT_THAT(ordinary.front().glyphIndex, Not(Eq(ordinary.back().glyphIndex)));
      const auto actual = LayoutFullWidthControlFixture(engine, source.controlled, vertical);
      ASSERT_THAT(actual, SizeIs(ordinary.size()));
      std::vector<uint32_t> clusters;
      for (size_t index = 0; index < actual.size(); ++index) {
        const auto& expected = ordinary[index];
        const auto& glyph = actual[index];
        clusters.push_back(glyph.cluster);
        EXPECT_THAT(glyph.glyphIndex, Eq(expected.glyphIndex));
        EXPECT_THAT(glyph.xPosition, DoubleNear(expected.xPosition, 1e-5));
        EXPECT_THAT(glyph.yPosition, DoubleNear(expected.yPosition, 1e-5));
        EXPECT_THAT(glyph.rotateDegrees, DoubleNear(expected.rotateDegrees, 1e-5));
      }
      EXPECT_THAT(clusters, testing::ElementsAreArray(source.clusters));
      if (!vertical) {
        EXPECT_THAT(ordinary.back().yPosition, Gt(ordinary.front().yPosition));
      }
    }
  }
}

TEST(TextEngineTest, BidiExcludedFullWidthVerticalControlsRetainSourceClusters) {
  CheckFullWidthControlSourceClusters(true);
}

TEST(TextEngineTest, BidiExcludedFullWidthWrappingControlsRetainSourceClusters) {
  CheckFullWidthControlSourceClusters(false);
}

void ExpectVisibleJoinerSourceGlyph(const std::vector<TextGlyph>& actual, const TextGlyph& expected,
                                    uint32_t cluster) {
  EXPECT_THAT(std::count_if(actual.begin(), actual.end(),
                            [&expected](const auto& glyph) {
                              return glyph.glyphIndex == expected.glyphIndex;
                            }),
              Eq(1));
  const auto found =
      std::find_if(actual.begin(), actual.end(), [cluster, &expected](const auto& glyph) {
        return glyph.cluster == cluster && glyph.glyphIndex == expected.glyphIndex;
      });
  EXPECT_NE(found, actual.end()) << "Missing source cluster " << cluster;
  if (found == actual.end()) {
    return;
  }
  EXPECT_THAT(found->glyphIndex, Eq(expected.glyphIndex));
  EXPECT_THAT(found->xPosition, DoubleNear(expected.xPosition, 1e-5));
  EXPECT_THAT(found->yPosition, DoubleNear(expected.yPosition, 1e-5));
  EXPECT_THAT(found->xAdvance, DoubleNear(expected.xAdvance, 1e-5));
  EXPECT_THAT(found->rotateDegrees, DoubleNear(expected.rotateDegrees, 1e-5));
}

void CheckJoinerControlTransparency(bool full, bool absoluteY = false) {
  Registry registry;
  FontManager fonts(registry);
  ASSERT_THAT(LoadResvgFont(fonts, "MPLUS1p-Regular.ttf", "Bidi Font"), Not(Eq(FontHandle{})));
  std::unique_ptr<TextBackend> backend;
  if (full) {
    backend = std::make_unique<TextBackendFull>(fonts, registry);
  } else {
    backend = std::make_unique<TextBackendSimple>(fonts, registry);
  }
  TextEngine engine(fonts, registry, std::move(backend));
  const auto layout = [&](const std::string& value) {
    components::ComputedTextComponent text;
    auto span = MakeSpan(value);
    if (absoluteY) {
      span.xList = {Lengthd(0)};
      span.yList = {Lengthd(20), Lengthd(20), Lengthd(100)};
    } else {
      span.xList = {Lengthd(0), Lengthd(0), Lengthd(100)};
    }
    text.spans.push_back(std::move(span));
    auto params = MakeTextParams(24);
    params.fontFamilies = {RcString("Bidi Font")};
    params.fontKerning = FontKerning::None;
    std::vector<TextGlyph> glyphs;
    for (const auto& run : engine.layout(text, params)) {
      glyphs.insert(glyphs.end(), run.glyphs.begin(), run.glyphs.end());
    }
    return glyphs;
  };
  const auto ordinary = layout("A\u200dB");
  const auto first = std::find_if(ordinary.begin(), ordinary.end(),
                                  [](const auto& glyph) { return glyph.cluster == 0; });
  const auto last = std::find_if(ordinary.begin(), ordinary.end(),
                                 [](const auto& glyph) { return glyph.cluster == 4; });
  ASSERT_NE(first, ordinary.end());
  ASSERT_NE(last, ordinary.end());
  ASSERT_THAT(first->glyphIndex, Gt(0));
  ASSERT_THAT(last->glyphIndex, Gt(0));
  EXPECT_THAT(first->glyphIndex, Not(Eq(last->glyphIndex)));
  EXPECT_THAT(absoluteY ? last->yPosition : last->xPosition, DoubleEq(100));
  for (const std::string& controls : {std::string("\u200e"), std::string("\u200e\u200f\u061c")}) {
    SCOPED_TRACE(controls);
    const auto actual = layout("A\u200d" + controls + "B");
    for (const TextGlyph* expected : {&*first, &*last}) {
      const uint32_t cluster = expected->cluster < 4
                                   ? expected->cluster
                                   : expected->cluster + static_cast<uint32_t>(controls.size());
      ExpectVisibleJoinerSourceGlyph(actual, *expected, cluster);
    }
  }
}

TEST(TextEngineTest, BidiJoinerControlsPreserveFollowingVisibleGlyphInBasicText) {
  CheckJoinerControlTransparency(false);
}

TEST(TextEngineTest, BidiJoinerControlsPreserveFollowingVisibleGlyphInFullText) {
  CheckJoinerControlTransparency(true);
}

TEST(TextEngineTest, BidiJoinerControlsPreserveAuthoredYInBothTextBackends) {
  CheckJoinerControlTransparency(false, true);
  CheckJoinerControlTransparency(true, true);
}

TEST(TextEngineTest, BidiControlsDoNotReapplyTheLogicalRtlParagraphOrigin) {
  Registry registry;
  FontManager fonts(registry);
  ASSERT_THAT(LoadResvgFont(fonts, "MPLUS1p-Regular.ttf", "Bidi Font"), Not(Eq(FontHandle{})));
  for (bool full : {false, true}) {
    SCOPED_TRACE(full);
    std::unique_ptr<TextBackend> backend;
    if (full) {
      backend = std::make_unique<TextBackendFull>(fonts, registry);
    } else {
      backend = std::make_unique<TextBackendSimple>(fonts, registry);
    }
    TextEngine engine(fonts, registry, std::move(backend));
    const auto layout = [&](const std::string& value) {
      components::ComputedTextComponent text;
      auto span = MakeSpan(value);
      span.xList = {Lengthd(100)};
      text.spans.push_back(std::move(span));
      auto params = MakeTextParams(24);
      params.fontFamilies = {RcString("Bidi Font")};
      params.fontKerning = FontKerning::None;
      std::vector<TextGlyph> glyphs;
      for (const auto& run : engine.layout(text, params)) {
        glyphs.insert(glyphs.end(), run.glyphs.begin(), run.glyphs.end());
      }
      return glyphs;
    };
    const auto ordinary = layout("אב");
    ASSERT_THAT(ordinary, SizeIs(2));
    const auto left = std::find_if(ordinary.begin(), ordinary.end(),
                                   [](const auto& glyph) { return glyph.cluster == 2; });
    const auto right = std::find_if(ordinary.begin(), ordinary.end(),
                                    [](const auto& glyph) { return glyph.cluster == 0; });
    ASSERT_NE(left, ordinary.end());
    ASSERT_NE(right, ordinary.end());
    ASSERT_THAT(left->glyphIndex, Gt(0));
    ASSERT_THAT(right->glyphIndex, Gt(0));
    EXPECT_THAT(left->xPosition, DoubleEq(100));
    EXPECT_THAT(right->xPosition, Gt(left->xPosition));
    const auto actual = layout("א\u200fב");
    ExpectVisibleJoinerSourceGlyph(actual, *left, 5u);
    ExpectVisibleJoinerSourceGlyph(actual, *right, 0u);
  }
}

TEST(TextEngineTest, BidiExcludedFullWidthDomControlsKeepSupplementaryAliasesAndPositionSlots) {
  for (bool vertical : {false, true}) {
    SCOPED_TRACE(vertical);
    const auto geometry = [&](std::string_view source) {
      ParseWarningSink warnings;
      const std::string style = vertical ? "writing-mode:vertical-rl" : "inline-size:1000px";
      auto parsed = parser::SVGParser::ParseSVG(
          "<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 200 200'>"
          "<text id='t' x='20' y='80' dx='0 1 2' rotate='0 10 20' "
          "font-family='Bidi Font' font-size='24' style='text-transform:full-width;" +
              style + "'>A<tspan>" + std::string(source) + "</tspan></text></svg>",
          warnings);
      if (parsed.hasError()) {
        ADD_FAILURE() << "Fixture SVG did not parse";
        return std::vector<std::tuple<Vector2d, Vector2d, double>>{};
      }
      auto document = std::move(parsed).result();
      const auto target = document.querySelector("#t");
      if (!target) {
        ADD_FAILURE() << "Fixture text element is missing";
        return std::vector<std::tuple<Vector2d, Vector2d, double>>{};
      }
      Registry& registry = document.registry();
      FontManager fonts(registry);
      EXPECT_THAT(LoadResvgFont(fonts, "MPLUS1p-Regular.ttf", "Bidi Font"), Not(Eq(FontHandle{})));
      TextEngine engine(fonts, registry, std::make_unique<TextBackendFull>(fonts, registry));
      const auto handle = target->unsafeEntityHandle();
      engine.prepareForElement(handle, warnings);
      EXPECT_THAT(engine.ensureComputedTextGeometryComponent(handle).runs, Not(IsEmpty()));
      EXPECT_THAT(engine.getNumberOfChars(handle), Eq(4));
      EXPECT_THAT(engine.getStartPositionOfChar(handle, 1),
                  Eq(engine.getStartPositionOfChar(handle, 2)));
      std::vector<std::tuple<Vector2d, Vector2d, double>> result;
      for (size_t index = 0; index < 4; ++index) {
        result.emplace_back(ValueOrTestFailure(engine.getStartPositionOfChar(handle, index)),
                            ValueOrTestFailure(engine.getEndPositionOfChar(handle, index)),
                            ValueOrTestFailure(engine.getRotationOfChar(handle, index)));
      }
      return result;
    };
    const auto ordinary = geometry("\U0001f600B");
    ASSERT_THAT(ordinary, SizeIs(4));
    EXPECT_THAT(std::get<0>(ordinary.back()), Not(Eq(std::get<1>(ordinary.back()))));
    EXPECT_THAT(std::get<2>(ordinary.back()), DoubleEq(20));
    EXPECT_THAT(geometry("\U0001f600\u200eB"), testing::ContainerEq(ordinary));
  }
}

TEST(TextEngineTest, BidiNormalPositionOnJoinerCannotSplitTheShapingChunk) {
  Registry registry;
  FontManager fonts(registry);
  ASSERT_THAT(static_cast<bool>(LoadResvgFont(fonts, "MPLUS1p-Regular.ttf", "Bidi Font")),
              testing::IsTrue());
  TextEngine engine(fonts, registry, std::make_unique<TextBackendSimple>(fonts, registry));
  components::ComputedTextComponent text;
  auto span = MakeSpan("אב\u200dג");
  span.xList = {Lengthd(20), std::nullopt, Lengthd(120)};
  text.spans.push_back(std::move(span));
  auto params = MakeTextParams(32);
  params.fontFamilies = {RcString("Bidi Font")};
  const auto runs = engine.layout(text, params);
  ASSERT_THAT(runs, ElementsAre(RunGlyphsAre(SizeIs(4))));
  std::vector<uint32_t> clusters;
  for (const auto& glyph : runs.front().glyphs) {
    clusters.push_back(glyph.cluster);
    if (glyph.cluster != 4) {
      EXPECT_THAT(glyph.glyphIndex, Gt(0));
    }
  }
  std::sort(clusters.begin(), clusters.end());
  EXPECT_THAT(clusters, ElementsAre(0u, 2u, 4u, 7u));
}

TEST(TextEngineTest, BidiNormalSimpleControlPreservesTheRealAvKerningPair) {
  Registry registry;
  FontManager fonts(registry);
  ASSERT_THAT(static_cast<bool>(LoadResvgFont(fonts, "NotoSans-Regular.ttf", "Bidi Font")),
              testing::IsTrue());
  TextEngine engine(fonts, registry, std::make_unique<TextBackendSimple>(fonts, registry));
  auto params = MakeTextParams(64);
  params.fontFamilies = {RcString("Bidi Font")};
  const auto layout = [&](std::string_view value) {
    components::ComputedTextComponent text;
    text.spans.push_back(MakeSpan(std::string(value)));
    std::vector<std::tuple<int, double, double>> result;
    for (const auto& run : engine.layout(text, params)) {
      for (const auto& glyph : run.glyphs) {
        result.emplace_back(glyph.glyphIndex, glyph.xPosition, glyph.xAdvance);
      }
    }
    return result;
  };
  const auto ordinary = layout("AV");
  ASSERT_THAT(ordinary, SizeIs(2));
  EXPECT_THAT(std::get<1>(ordinary[1]), Lt(std::get<2>(ordinary[0])));
  EXPECT_THAT(layout("A\u200eV"), testing::ContainerEq(ordinary));
}

TEST(TextEngineTest, BidiNormalManyPaintSpansExamineOnlyIndexedRunCandidates) {
  Registry registry;
  FontManager fonts(registry);
  ASSERT_THAT(static_cast<bool>(LoadResvgFont(fonts, "Amiri-Regular.ttf", "Bidi Font")),
              testing::IsTrue());
  TextEngine engine(fonts, registry, std::make_unique<TextBackendSimple>(fonts, registry));
  components::ComputedTextComponent text;
  constexpr size_t kSpans = 512;
  for (size_t index = 0; index < kSpans; ++index) {
    auto span = MakeSpan(index % 2 ? "م" : "a");
    span.startsNewChunk = index == 0;
    span.fontKerning = FontKerning::None;
    text.spans.push_back(std::move(span));
  }
  auto params = MakeTextParams(16);
  params.fontFamilies = {RcString("Bidi Font")};
  const auto runs = engine.layout(text, params);
  EXPECT_THAT(runs, SizeIs(kSpans));
  EXPECT_THAT(runs, Each(RunGlyphsAre(SizeIs(1))));
  // Include binary-search comparisons and the candidate that ends each intersection scan.
  EXPECT_THAT(engine.bidiRunCandidatesForTesting(),
              testing::AllOf(testing::Ge(kSpans), testing::Le(kSpans * 12)));
}

class BidiCandidateCountingBackend : public ScriptedTextBackend {
public:
  mutable size_t shapeCalls = 0;
  ShapedRun shapeRun(FontHandle font, float size, std::string_view text, size_t offset,
                     size_t length, bool vertical, FontVariant variant,
                     bool logical) const override {
    ++shapeCalls;
    return ScriptedTextBackend::shapeRun(font, size, text, offset, length, vertical, variant,
                                         logical);
  }
};

TEST(TextEngineTest, BidiNormalCandidateRefusalStopsBeforeFurtherIntersectionsOrShaping) {
  components::ComputedTextComponent text;
  std::string value;
  for (size_t index = 0; index < 16; ++index) {
    value += "aא";
  }
  text.spans.push_back(MakeSpan(value));
  for (size_t limit : {0u, 1u, 2u, 7u}) {
    SCOPED_TRACE(limit);
    Registry registry;
    FontManager fonts(registry);
    auto backend = std::make_unique<BidiCandidateCountingBackend>();
    auto* counting = backend.get();
    TextEngine engine(fonts, registry, std::move(backend));
    engine.setBidiRunCandidateLimitForTesting(limit);
    EXPECT_THAT(engine.layout(text, MakeTextParams(20)), IsEmpty());
    EXPECT_THAT(engine.bidiRunCandidatesForTesting(), Eq(limit + 1));
    EXPECT_THAT(counting->shapeCalls, Eq(0u));
  }
  Registry registry;
  FontManager fonts(registry);
  auto backend = std::make_unique<BidiCandidateCountingBackend>();
  auto* counting = backend.get();
  TextEngine engine(fonts, registry, std::move(backend));
  EXPECT_THAT(engine.layout(text, MakeTextParams(20)), Not(IsEmpty()));
  EXPECT_THAT(counting->shapeCalls, Gt(0u));
}

std::vector<double> BidiLengthDomGeometry(std::string_view adjust, bool split) {
  const std::string body =
      split ? "<tspan fill='red'>אב</tspan><tspan fill='blue'>גד</tspan>" : "אבגד";
  const std::string source =
      "<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 300 150'>"
      "<text id='t' x='20' y='80' font-family='Length Font' font-size='32' font-kerning='none'>"
      "<tspan id='owner' textLength='100' lengthAdjust='" +
      std::string(adjust) + "'>" + body + "</tspan><tspan id='tail'>X</tspan></text></svg>";
  ParseWarningSink warnings;
  auto parsed = parser::SVGParser::ParseSVG(source, warnings);
  EXPECT_THAT(parsed, ParseResultIs(_));
  if (parsed.hasError()) {
    return {};
  }
  auto document = std::move(parsed).result();
  const auto root = document.querySelector("#t");
  const auto owner = document.querySelector("#owner");
  const auto tail = document.querySelector("#tail");
  EXPECT_THAT(root, testing::Optional(_));
  EXPECT_THAT(owner, testing::Optional(_));
  EXPECT_THAT(tail, testing::Optional(_));
  if (!root || !owner || !tail) {
    return {};
  }
  Registry& registry = document.registry();
  FontManager fonts(registry);
  const auto font = LoadResvgFont(fonts, "MPLUS1p-Regular.ttf", "Length Font");
  EXPECT_THAT(static_cast<bool>(font), testing::IsTrue());
  TextEngine engine(fonts, registry, std::make_unique<TextBackendFull>(fonts, registry));
  engine.prepareForElement(root->unsafeEntityHandle(), warnings);
  EXPECT_THAT(engine.getNumberOfChars(owner->unsafeEntityHandle()), Eq(4));
  const auto& geometry = engine.ensureComputedTextGeometryComponent(root->unsafeEntityHandle());
  EXPECT_THAT(geometry.runs, Not(IsEmpty()));
  std::vector<double> result{
      std::numeric_limits<double>::infinity(), -std::numeric_limits<double>::infinity(),
      ValueOrTestFailure(engine.getStartPositionOfChar(tail->unsafeEntityHandle(), 0)).x};
  for (size_t index = 0; index < 4; ++index) {
    const double start =
        ValueOrTestFailure(engine.getStartPositionOfChar(owner->unsafeEntityHandle(), index)).x;
    const double end =
        ValueOrTestFailure(engine.getEndPositionOfChar(owner->unsafeEntityHandle(), index)).x;
    result[0] = std::min({result[0], start, end});
    result[1] = std::max({result[1], start, end});
    result.push_back(start);
    result.push_back(end);
  }
  return result;
}

TEST(TextEngineTest, BidiNormalTextLengthUsesVisualExtentAcrossRealDomPaintSpans) {
  Registry registry;
  FontManager fonts(registry);
  const auto font = LoadResvgFont(fonts, "MPLUS1p-Regular.ttf", "Length Font");
  ASSERT_THAT(static_cast<bool>(font), testing::IsTrue());
  TextBackendFull backend(fonts, registry);
  const std::string word = "אבגד";
  const auto native =
      backend.shapeRunNoKerning(font, 32, word, 0, word.size(), false, FontVariant::Normal, false);
  ASSERT_THAT(native.glyphs, SizeIs(4));
  EXPECT_THAT(native.glyphs,
              Each(Field("glyphIndex", &TextBackend::ShapedGlyph::glyphIndex, Gt(0))));
  double advance = 0;
  for (const auto& glyph : native.glyphs) {
    advance += glyph.xAdvance;
  }
  ASSERT_THAT(advance, Gt(0));
  for (const std::string_view adjust : {"spacing", "spacingAndGlyphs"}) {
    SCOPED_TRACE(adjust);
    const auto whole = BidiLengthDomGeometry(adjust, false);
    const auto split = BidiLengthDomGeometry(adjust, true);
    ASSERT_THAT(whole, SizeIs(11));
    ASSERT_THAT(split, SizeIs(11));
    const double trailing = adjust == "spacing" ? (100 - advance) / 3 : 0;
    EXPECT_THAT(whole[0], DoubleEq(20));
    EXPECT_THAT(whole[1] - whole[0], DoubleEq(100));
    EXPECT_THAT(whole[2], DoubleEq(120 + trailing));
    for (size_t index = 0; index < whole.size(); ++index) {
      SCOPED_TRACE(index);
      EXPECT_THAT(split[index], DoubleEq(whole[index]));
    }
  }
}

struct BidiOwnerDomSnapshot {
  bool preserved = false;
  size_t visualGlyphs = 0;
  std::vector<std::pair<double, double>> ownerCells;
  std::vector<std::pair<double, double>> rootCells;
  std::vector<uint32_t> firstSourceClusters;
  double tailX = 0;
};

std::vector<std::pair<double, double>> DomInlineCells(TextEngine& engine, EntityHandle handle) {
  std::vector<std::pair<double, double>> result;
  const long count = engine.getNumberOfChars(handle);
  for (long index = 0; index < count; ++index) {
    result.emplace_back(ValueOrTestFailure(engine.getStartPositionOfChar(handle, index)).x,
                        ValueOrTestFailure(engine.getEndPositionOfChar(handle, index)).x);
  }
  return result;
}

std::pair<double, double> DomInlineBounds(const std::vector<std::pair<double, double>>& cells) {
  double left = std::numeric_limits<double>::infinity();
  double right = -std::numeric_limits<double>::infinity();
  for (const auto& [start, end] : cells) {
    left = std::min({left, start, end});
    right = std::max({right, start, end});
  }
  return {left, right};
}

std::string BidiOwnerDomSource(std::string_view adjust, bool nested, bool interleaved,
                               std::string_view tailAttributes) {
  const std::string parent =
      nested ? " textLength='160' lengthAdjust='" + std::string(adjust) + "'" : "";
  const std::string childAdjust = nested ? "spacingAndGlyphs" : std::string(adjust);
  const std::string childBody = interleaved ? "ab אב" : "אבגד";
  const std::string leading = interleaved ? "" : "A";
  const std::string sibling = interleaved ? "<tspan>גד</tspan>" : "";
  return "<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 300 150'>"
         "<text id='t' x='20' y='80' font-family='Length Font' font-size='32' font-kerning='none'" +
         parent + ">" + leading + "<tspan id='owner' textLength='" + (nested ? "60" : "100") +
         "' lengthAdjust='" + childAdjust + "'>" + childBody + "</tspan>" + sibling +
         "<tspan id='tail' " + std::string(tailAttributes) + ">X</tspan></text></svg>";
}

std::vector<uint32_t> OwnerSourceClusters(const components::ComputedTextComponent& text,
                                          std::span<const TextRun> runs, Entity owner) {
  size_t ownerSpans = 0;
  std::vector<uint32_t> result;
  for (size_t index = 0; index < text.spans.size() && index < runs.size(); ++index) {
    if (text.spans[index].sourceEntity != owner) {
      continue;
    }
    ++ownerSpans;
    for (const auto& glyph : runs[index].glyphs) {
      result.push_back(glyph.cluster);
    }
  }
  EXPECT_THAT(ownerSpans, Gt(0u));
  EXPECT_THAT(result, Not(IsEmpty()));
  return result;
}

std::optional<BidiOwnerDomSnapshot> CaptureBidiOwnerDom(std::string_view adjust, bool nested,
                                                        bool interleaved,
                                                        std::string_view tailAttributes = "") {
  const std::string source = BidiOwnerDomSource(adjust, nested, interleaved, tailAttributes);
  ParseWarningSink warnings;
  auto parsed = parser::SVGParser::ParseSVG(source, warnings);
  EXPECT_THAT(parsed, ParseResultIs(_));
  if (parsed.hasError()) {
    return std::nullopt;
  }
  auto document = std::move(parsed).result();
  const auto root = document.querySelector("#t");
  const auto owner = document.querySelector("#owner");
  const auto tail = document.querySelector("#tail");
  if (!root || !owner || !tail) {
    ADD_FAILURE() << "missing fixture text owner";
    return std::nullopt;
  }
  Registry& registry = document.registry();
  FontManager fonts(registry);
  const auto font = LoadResvgFont(fonts, "MPLUS1p-Regular.ttf", "Length Font");
  EXPECT_THAT(static_cast<bool>(font), testing::IsTrue());
  TextEngine engine(fonts, registry, std::make_unique<TextBackendFull>(fonts, registry));
  engine.prepareForElement(root->unsafeEntityHandle(), warnings);
  const auto& geometry = engine.ensureComputedTextGeometryComponent(root->unsafeEntityHandle());
  EXPECT_THAT(geometry.runs, Not(IsEmpty()));
  if (geometry.runs.empty()) {
    return std::nullopt;
  }
  BidiOwnerDomSnapshot result;
  result.ownerCells = DomInlineCells(engine, owner->unsafeEntityHandle());
  result.rootCells = DomInlineCells(engine, root->unsafeEntityHandle());
  result.tailX = ValueOrTestFailure(engine.getStartPositionOfChar(tail->unsafeEntityHandle(), 0)).x;
  result.preserved = engine.bidiNestedOwnersPreservedForTesting();
  for (const auto& run : geometry.runs) {
    for (const auto& glyph : run.glyphs) {
      EXPECT_THAT(glyph.glyphIndex, Gt(0));
      result.visualGlyphs += glyph.visualOrder.has_value();
    }
  }
  const auto& text =
      registry.get<components::ComputedTextComponent>(root->unsafeEntityHandle().entity());
  result.firstSourceClusters =
      OwnerSourceClusters(text, geometry.runs, owner->unsafeEntityHandle().entity());
  return result;
}

TEST(TextEngineTest, BidiNormalContiguousNestedLengthOwnersKeepTheFixedChildExtent) {
  for (std::string_view adjust : {"spacing", "spacingAndGlyphs"}) {
    SCOPED_TRACE(adjust);
    const auto result = CaptureBidiOwnerDom(adjust, true, false);
    ASSERT_THAT(result.has_value(), testing::IsTrue());
    EXPECT_THAT(result->preserved, testing::IsFalse());
    EXPECT_THAT(result->visualGlyphs, Gt(0));
    ASSERT_THAT(result->ownerCells, SizeIs(4));
    const auto [left, right] = DomInlineBounds(result->ownerCells);
    EXPECT_THAT(right - left, DoubleEq(60));
    const auto [outerLeft, outerRight] = DomInlineBounds(result->rootCells);
    EXPECT_THAT(outerLeft, DoubleEq(20));
    EXPECT_THAT(outerRight - outerLeft, DoubleEq(160));
  }
}

TEST(TextEngineTest, BidiNormalInterleavedNestedLengthOwnerPreservesPriorLayoutCapability) {
  const auto result = CaptureBidiOwnerDom("spacingAndGlyphs", true, true);
  ASSERT_THAT(result.has_value(), testing::IsTrue());
  EXPECT_THAT(result->preserved, testing::IsTrue());
  EXPECT_THAT(result->visualGlyphs, Eq(0u));
  EXPECT_THAT(result->firstSourceClusters, ElementsAre(0u, 1u, 2u, 3u, 5u));
  ASSERT_THAT(result->ownerCells, SizeIs(5));
  const auto [left, right] = DomInlineBounds(result->ownerCells);
  EXPECT_THAT(right - left, DoubleEq(60));
  const auto [outerLeft, outerRight] = DomInlineBounds(result->rootCells);
  EXPECT_THAT(outerLeft, DoubleEq(20));
  EXPECT_THAT(outerRight - outerLeft, DoubleEq(160));
}

TEST(TextEngineTest, BidiNormalSingleDisjointLengthOwnerKeepsItsTargetAndLogicalContinuation) {
  Registry registry;
  FontManager fonts(registry);
  const auto font = LoadResvgFont(fonts, "MPLUS1p-Regular.ttf", "Length Font");
  ASSERT_THAT(static_cast<bool>(font), testing::IsTrue());
  TextBackendFull backend(fonts, registry);
  double natural = 0;
  for (const std::string_view text : {"ab ", "אבגד"}) {
    const auto shaped = backend.shapeRunNoKerning(font, 32, text, 0, text.size(), false,
                                                  FontVariant::Normal, false);
    ASSERT_THAT(shaped.glyphs, Not(IsEmpty()));
    for (const auto& glyph : shaped.glyphs) {
      natural += glyph.xAdvance;
    }
  }
  for (const std::string_view adjust : {"spacing", "spacingAndGlyphs"}) {
    for (const std::string_view tail : {"y='110'", "x='200' y='110'"}) {
      SCOPED_TRACE(testing::Message() << adjust << ": " << tail);
      const auto result = CaptureBidiOwnerDom(adjust, false, true, tail);
      ASSERT_THAT(result.has_value(), testing::IsTrue());
      EXPECT_THAT(result->preserved, testing::IsFalse());
      EXPECT_THAT(result->visualGlyphs, Gt(0));
      ASSERT_THAT(result->ownerCells, SizeIs(5));
      const auto [left, right] = DomInlineBounds(result->ownerCells);
      EXPECT_THAT(left, DoubleEq(20));
      EXPECT_THAT(right - left, DoubleEq(100));
      const double carry = adjust == "spacing" ? (100 - natural) / 4 : 0;
      EXPECT_THAT(result->tailX, DoubleEq(tail.front() == 'x' ? 200 : 120 + carry));
    }
  }
}

class BidiBacktrackingBackend : public ScriptedTextBackend {
public:
  ShapedRun shapeRun(FontHandle font, float size, std::string_view text, size_t offset,
                     size_t length, bool vertical, FontVariant variant,
                     bool logical) const override {
    auto result =
        ScriptedTextBackend::shapeRun(font, size, text, offset, length, vertical, variant, logical);
    for (auto& glyph : result.glyphs) {
      glyph.xKern = 0;
      glyph.yAdvance = 0;
    }
    return result;
  }
};

struct EqualRangeOwnerProfile {
  std::vector<std::string_view> adjustments;
  bool preserved;
  bool negativeDx = true;
};

std::string EqualRangeOwnerSource(const EqualRangeOwnerProfile& profile, size_t precedingNodes) {
  std::string result = "<svg xmlns='http://www.w3.org/2000/svg' viewBox='-100 0 300 200'>";
  for (size_t index = 0; index < precedingNodes; ++index) {
    result += "<g/>";
  }
  for (size_t index = 0; index < profile.adjustments.size(); ++index) {
    const std::string tag = index == 0 ? "text" : "tspan";
    result += "<" + tag + " id='o" + std::to_string(index) + "' textLength='60' lengthAdjust='" +
              std::string(profile.adjustments[index]) + "'";
    if (index == 0) {
      result += " x='0' y='80' font-size='20' font-kerning='none'";
    }
    if (index + 1 == profile.adjustments.size() && profile.negativeDx) {
      result += " dx='0 -30 0'";
    }
    result += ">";
  }
  result += "AאB";
  for (size_t index = profile.adjustments.size(); index-- > 0;) {
    result += index == 0 ? "</text>" : "</tspan>";
  }
  return result + "</svg>";
}

/// Removing only empty spans preserves cells while making sole-child owner intervals identical.
void RemoveEmptyOwnerSpans(components::ComputedTextComponent& text) {
  std::vector<size_t> offsets{0};
  decltype(text.spans) retained;
  for (const auto& span : text.spans) {
    if (span.start != span.end) {
      retained.push_back(span);
    }
    offsets.push_back(retained.size());
  }
  for (auto& [owner, range] : text.ownerSpanRanges) {
    (void)owner;
    range = {offsets[range.begin], offsets[range.end]};
  }
  text.spans = std::move(retained);
}

std::vector<Entity> EqualRangeOwnerEntities(SVGDocument& document, size_t count) {
  std::vector<Entity> owners;
  for (size_t index = 0; index < count; ++index) {
    const auto element = document.querySelector("#o" + std::to_string(index));
    EXPECT_THAT(element, testing::Optional(_));
    if (!element) {
      return {};
    }
    owners.push_back(element->unsafeEntityHandle().entity());
  }
  return owners;
}

void ReorderEqualRangeOwners(components::ComputedTextComponent& text,
                             std::span<const Entity> owners, std::span<const size_t> order,
                             size_t buckets) {
  auto original = std::move(text.ownerSpanRanges);
  text.ownerSpanRanges.clear();
  text.ownerSpanRanges.rehash(buckets);
  for (const auto& [owner, range] : original) {
    if (std::find(owners.begin(), owners.end(), owner) == owners.end()) {
      text.ownerSpanRanges.emplace(owner, range);
    }
  }
  const auto first = original.at(owners.front());
  for (size_t index : order) {
    const auto range = original.at(owners[index]);
    EXPECT_THAT(range.begin, Eq(first.begin));
    EXPECT_THAT(range.end, Eq(first.end));
    text.ownerSpanRanges.emplace(owners[index], range);
  }
}

std::optional<BidiOwnerDomSnapshot> CaptureEqualRangeOwnerProfile(
    const EqualRangeOwnerProfile& profile, std::span<const size_t> order, size_t buckets,
    size_t precedingNodes = 0) {
  ParseWarningSink warnings;
  auto parsed =
      parser::SVGParser::ParseSVG(EqualRangeOwnerSource(profile, precedingNodes), warnings);
  EXPECT_THAT(parsed, ParseResultIs(_));
  if (parsed.hasError()) {
    return std::nullopt;
  }
  auto document = std::move(parsed).result();
  const auto owners = EqualRangeOwnerEntities(document, profile.adjustments.size());
  if (owners.size() != profile.adjustments.size()) {
    return std::nullopt;
  }
  auto& registry = document.registry();
  FontManager fonts(registry);
  TextEngine engine(fonts, registry, std::make_unique<BidiBacktrackingBackend>());
  engine.prepareForElement(EntityHandle(registry, owners.front()), warnings);
  auto& text = registry.get<components::ComputedTextComponent>(owners.front());
  RemoveEmptyOwnerSpans(text);
  ReorderEqualRangeOwners(text, owners, order, buckets);
  auto params = MakeTextParams(20);
  params.textLength = Lengthd(60);
  params.lengthAdjust = profile.adjustments.front() == "spacingAndGlyphs"
                            ? LengthAdjust::SpacingAndGlyphs
                            : LengthAdjust::Spacing;
  const auto runs = engine.layout(text, params);
  BidiOwnerDomSnapshot result;
  result.preserved = engine.bidiNestedOwnersPreservedForTesting();
  for (const auto& run : runs) {
    for (const auto& glyph : run.glyphs) {
      EXPECT_THAT(glyph.glyphIndex, Gt(0));
      result.rootCells.emplace_back(glyph.xPosition, glyph.xPosition + glyph.xAdvance);
      result.visualGlyphs += glyph.visualOrder.has_value();
    }
  }
  return result;
}

void CheckEqualRangeOwnerOrders(const EqualRangeOwnerProfile& profile) {
  std::vector<size_t> order;
  for (size_t index = 0; index < profile.adjustments.size(); ++index) {
    order.push_back(index);
  }
  do {
    for (size_t buckets : {2u, 17u}) {
      for (size_t precedingNodes : {0u, 1u}) {
        SCOPED_TRACE(testing::Message()
                     << testing::PrintToString(profile.adjustments) << ": "
                     << testing::PrintToString(order) << ": " << buckets << ": " << precedingNodes);
        const auto result = CaptureEqualRangeOwnerProfile(profile, order, buckets, precedingNodes);
        ASSERT_THAT(result.has_value(), testing::IsTrue());
        ASSERT_THAT(result->rootCells, SizeIs(3));
        EXPECT_THAT(result->preserved, Eq(profile.preserved));
        EXPECT_THAT(result->visualGlyphs, Eq(profile.preserved ? 0u : 3u));
      }
    }
  } while (std::next_permutation(order.begin(), order.end()));
}

TEST(TextEngineTest, BidiNormalEqualRangeOwnersFollowAuthoredAncestryInEitherMapOrder) {
  CheckEqualRangeOwnerOrders({{"spacingAndGlyphs", "spacing"}, true});
  CheckEqualRangeOwnerOrders({{"spacing", "spacingAndGlyphs"}, false});
  CheckEqualRangeOwnerOrders({{"spacingAndGlyphs", "spacing"}, false, false});
}

TEST(TextEngineTest, BidiNormalEqualRangeOwnersRetainMultipleManagedAncestorScopes) {
  CheckEqualRangeOwnerOrders({{"spacingAndGlyphs", "spacing", "spacing"}, true});
  CheckEqualRangeOwnerOrders({{"spacing", "spacingAndGlyphs", "spacing"}, true});
  CheckEqualRangeOwnerOrders({{"spacing", "spacing", "spacingAndGlyphs"}, false});
}

TEST(TextEngineTest, BidiNormalEqualRangeDeepOwnerChainRetainsItsSupportedLeafScaling) {
  EqualRangeOwnerProfile profile{std::vector<std::string_view>(64, "spacing"), false};
  profile.adjustments.back() = "spacingAndGlyphs";
  std::vector<size_t> order;
  for (size_t index = 0; index < profile.adjustments.size(); ++index) {
    order.push_back(index);
  }
  for (bool reverse : {false, true}) {
    SCOPED_TRACE(reverse);
    if (reverse) {
      std::reverse(order.begin(), order.end());
    }
    const auto result = CaptureEqualRangeOwnerProfile(profile, order, 17);
    ASSERT_THAT(result.has_value(), testing::IsTrue());
    EXPECT_THAT(result->preserved, testing::IsFalse());
    EXPECT_THAT(result->rootCells, SizeIs(3));
    EXPECT_THAT(result->visualGlyphs, Eq(3u));
  }
}

std::optional<BidiOwnerDomSnapshot> CaptureBacktrackingOwnerProfile(bool bidi,
                                                                    bool laterPaintReset) {
  const std::string middle = bidi ? "א" : "Z";
  const std::string body =
      laterPaintReset ? "A<tspan x='-10'>" + middle + "</tspan>B" : "A" + middle + "B";
  const std::string displacement = laterPaintReset ? "" : " dx='0 -30 0'";
  ParseWarningSink warnings;
  auto parsed = parser::SVGParser::ParseSVG(
      "<svg xmlns='http://www.w3.org/2000/svg' viewBox='-100 0 300 200'>"
      "<text id='t' x='-20' y='80' font-size='20' font-kerning='none' textLength='100'"
      " lengthAdjust='spacingAndGlyphs'>P<tspan id='owner' textLength='60'" +
          displacement + ">" + body + "</tspan>Q</text></svg>",
      warnings);
  EXPECT_THAT(parsed, ParseResultIs(_));
  if (parsed.hasError()) {
    return std::nullopt;
  }
  auto document = std::move(parsed).result();
  const auto root = document.querySelector("#t");
  const auto owner = document.querySelector("#owner");
  if (!root || !owner) {
    ADD_FAILURE() << "missing fixture owner";
    return std::nullopt;
  }
  auto& registry = document.registry();
  FontManager fonts(registry);
  TextEngine engine(fonts, registry, std::make_unique<BidiBacktrackingBackend>());
  engine.prepareForElement(root->unsafeEntityHandle(), warnings);
  const auto& geometry = engine.ensureComputedTextGeometryComponent(root->unsafeEntityHandle());
  EXPECT_THAT(geometry.runs, Not(IsEmpty()));
  BidiOwnerDomSnapshot result;
  result.preserved = engine.bidiNestedOwnersPreservedForTesting();
  result.rootCells = DomInlineCells(engine, root->unsafeEntityHandle());
  result.ownerCells = DomInlineCells(engine, owner->unsafeEntityHandle());
  for (const auto& run : geometry.runs) {
    for (const auto& glyph : run.glyphs) {
      EXPECT_THAT(glyph.glyphIndex, Gt(0));
      result.visualGlyphs += glyph.visualOrder.has_value();
    }
  }
  return result;
}

TEST(TextEngineTest, BidiNormalScalingParentWithPotentiallyBacktrackingChildPreservesPriorLayout) {
  for (bool laterPaintReset : {false, true}) {
    SCOPED_TRACE(laterPaintReset);
    const auto legacy = CaptureBacktrackingOwnerProfile(false, laterPaintReset);
    const auto bidi = CaptureBacktrackingOwnerProfile(true, laterPaintReset);
    ASSERT_THAT(legacy.has_value(), testing::IsTrue());
    ASSERT_THAT(bidi.has_value(), testing::IsTrue());
    ASSERT_THAT(legacy->rootCells, SizeIs(5));
    ASSERT_THAT(legacy->ownerCells, SizeIs(3));
    EXPECT_THAT(legacy->preserved, testing::IsFalse());
    EXPECT_THAT(bidi->preserved, testing::IsTrue());
    EXPECT_THAT(bidi->visualGlyphs, Eq(0u));
    // Both scripts have the same independently specified ten-pixel metrics in this fixture.
    EXPECT_THAT(bidi->rootCells, testing::ElementsAreArray(legacy->rootCells));
    EXPECT_THAT(bidi->ownerCells, testing::ElementsAreArray(legacy->ownerCells));
  }
}

BidiOwnerDomSnapshot CaptureSyntheticBacktrackingOwner(bool bidi) {
  Registry registry;
  FontManager fonts(registry);
  TextEngine engine(fonts, registry, std::make_unique<BidiBacktrackingBackend>());
  components::ComputedTextComponent text;
  auto span = MakeSpan(bidi ? "AאB" : "AZB");
  span.xList = {Lengthd(-20)};
  span.dxList = {Lengthd(0), Lengthd(-30), Lengthd(0)};
  span.textLength = Lengthd(60);
  span.lengthAdjust = LengthAdjust::Spacing;
  text.spans.push_back(std::move(span));
  auto params = MakeTextParams(20);
  params.textLength = Lengthd(100);
  params.lengthAdjust = LengthAdjust::SpacingAndGlyphs;
  const auto runs = engine.layout(text, params);
  BidiOwnerDomSnapshot result;
  result.preserved = engine.bidiNestedOwnersPreservedForTesting();
  for (const auto& run : runs) {
    for (const auto& glyph : run.glyphs) {
      result.rootCells.emplace_back(glyph.xPosition, glyph.xPosition + glyph.xAdvance);
      result.visualGlyphs += glyph.visualOrder.has_value();
    }
  }
  return result;
}

TEST(TextEngineTest, BidiNormalSyntheticScalingParentUsesTheSameBacktrackingCapabilityBoundary) {
  const auto legacy = CaptureSyntheticBacktrackingOwner(false);
  const auto bidi = CaptureSyntheticBacktrackingOwner(true);
  ASSERT_THAT(legacy.rootCells, SizeIs(3));
  EXPECT_THAT(legacy.preserved, testing::IsFalse());
  EXPECT_THAT(bidi.preserved, testing::IsTrue());
  EXPECT_THAT(bidi.visualGlyphs, Eq(0u));
  EXPECT_THAT(bidi.rootCells, testing::ElementsAreArray(legacy.rootCells));
}

std::vector<TextRun> BidiBacktrackingDomLayout(std::string_view adjust) {
  const std::string target =
      adjust.empty() ? "" : " textLength='60' lengthAdjust='" + std::string(adjust) + "'";
  ParseWarningSink warnings;
  auto parsed = parser::SVGParser::ParseSVG(
      "<svg xmlns='http://www.w3.org/2000/svg' viewBox='-100 0 300 200'>"
      "<text id='t' x='-20' y='80' dx='0 -30 0' font-size='20' font-kerning='none'" +
          target + ">AאB</text></svg>",
      warnings);
  EXPECT_THAT(parsed, ParseResultIs(_));
  if (parsed.hasError()) {
    return {};
  }
  auto document = std::move(parsed).result();
  const auto targetElement = document.querySelector("#t");
  EXPECT_THAT(targetElement, testing::Optional(_));
  if (!targetElement) {
    return {};
  }
  auto& registry = document.registry();
  FontManager fonts(registry);
  TextEngine engine(fonts, registry, std::make_unique<BidiBacktrackingBackend>());
  const auto handle = targetElement->unsafeEntityHandle();
  engine.prepareForElement(handle, warnings);
  return engine.ensureComputedTextGeometryComponent(handle).runs;
}

std::vector<TextRun> BidiBacktrackingSyntheticLayout(std::string_view adjust) {
  Registry registry;
  FontManager fonts(registry);
  TextEngine engine(fonts, registry, std::make_unique<BidiBacktrackingBackend>());
  components::ComputedTextComponent text;
  auto span = MakeSpan("AאB");
  span.xList = {Lengthd(-20)};
  span.dxList = {Lengthd(0), Lengthd(-30), Lengthd(0)};
  text.spans.push_back(std::move(span));
  auto params = MakeTextParams(20);
  if (!adjust.empty()) {
    params.textLength = Lengthd(60);
  }
  params.lengthAdjust =
      adjust == "spacingAndGlyphs" ? LengthAdjust::SpacingAndGlyphs : LengthAdjust::Spacing;
  return engine.layout(text, params);
}

TEST(TextEngineTest, BidiNormalBacktrackingLengthUsesVisualBoundsAndAppliesTheTargetOnce) {
  for (bool dom : {false, true}) {
    for (std::string_view adjust : {"", "spacing", "spacingAndGlyphs"}) {
      SCOPED_TRACE(testing::Message() << dom << ": " << adjust);
      const auto runs =
          dom ? BidiBacktrackingDomLayout(adjust) : BidiBacktrackingSyntheticLayout(adjust);
      ASSERT_THAT(runs, SizeIs(1));
      ASSERT_THAT(runs.front().glyphs, SizeIs(3));
      std::vector<double> origins;
      std::vector<double> advances;
      for (const auto& glyph : runs.front().glyphs) {
        origins.push_back(glyph.xPosition);
        advances.push_back(glyph.xAdvance);
      }
      if (adjust.empty()) {
        // The unadjusted cells have independently specified bounds [-20, 10].
        EXPECT_THAT(origins, ElementsAre(0, -20, -10));
        EXPECT_THAT(advances, Each(DoubleEq(10)));
      } else if (adjust == "spacing") {
        // Initial extent30 gives delta30 and15 per gap. Anchoring translates the new minimum.
        EXPECT_THAT(origins, ElementsAre(-15, -20, 5));
        EXPECT_THAT(advances, Each(DoubleEq(10)));
      } else {
        EXPECT_THAT(origins, ElementsAre(20, -20, 0));
        EXPECT_THAT(advances, Each(DoubleEq(20)));
      }
    }
  }
}

TEST(TextEngineTest, BidiNormalParentKeepsBacktrackingChildExtentAndLogicalCarrySeparate) {
  ParseWarningSink warnings;
  auto parsed = parser::SVGParser::ParseSVG(
      "<svg xmlns='http://www.w3.org/2000/svg' viewBox='-100 0 300 200'>"
      "<text id='t' x='-20' y='80' font-size='20' font-kerning='none' textLength='100'>P"
      "<tspan id='owner' textLength='60' dx='0 -30 0'>AאB</tspan>"
      "<tspan id='tail'>Q</tspan></text></svg>",
      warnings);
  ASSERT_THAT(parsed, ParseResultIs(_));
  auto document = std::move(parsed).result();
  const auto root = document.querySelector("#t");
  const auto owner = document.querySelector("#owner");
  const auto tail = document.querySelector("#tail");
  ASSERT_THAT(root, testing::Optional(_));
  ASSERT_THAT(owner, testing::Optional(_));
  ASSERT_THAT(tail, testing::Optional(_));
  auto& registry = document.registry();
  FontManager fonts(registry);
  TextEngine engine(fonts, registry, std::make_unique<BidiBacktrackingBackend>());
  engine.prepareForElement(root->unsafeEntityHandle(), warnings);
  const auto cells = DomInlineCells(engine, owner->unsafeEntityHandle());
  EXPECT_THAT(cells,
              ElementsAre(std::pair(7.5, 17.5), std::pair(12.5, 2.5), std::pair(27.5, 37.5)));
  const auto [childLeft, childRight] = DomInlineBounds(cells);
  EXPECT_THAT(childRight - childLeft, DoubleEq(35));
  const auto [left, right] = DomInlineBounds(DomInlineCells(engine, root->unsafeEntityHandle()));
  EXPECT_THAT(left, DoubleEq(-20));
  EXPECT_THAT(right, DoubleEq(80));
  EXPECT_THAT(engine.getStartPositionOfChar(tail->unsafeEntityHandle(), 0),
              testing::Optional(testing::Field("x", &Vector2d::x, DoubleEq(70))));
}

class BidiMarkEndpointBackend : public BidiBacktrackingBackend {
public:
  ShapedRun shapeRun(FontHandle font, float size, std::string_view text, size_t offset,
                     size_t length, bool vertical, FontVariant variant,
                     bool logical) const override {
    auto result = BidiBacktrackingBackend::shapeRun(font, size, text, offset, length, vertical,
                                                    variant, logical);
    for (auto& glyph : result.glyphs) {
      const auto [cp, bytes] = Utf8::NextCodepoint(text.substr(glyph.cluster));
      (void)bytes;
      if (cp == 0x05b0) {
        glyph.xAdvance = 0;
        glyph.xOffset = -40;
        glyph.yOffset = -20;
      }
    }
    return result;
  }
};

TEST(TextEngineTest, BidiNormalZeroAdvanceMarkInkDoesNotExpandTheBaseCharacterCell) {
  for (bool markFirst : {false, true}) {
    SCOPED_TRACE(markFirst);
    ParseWarningSink warnings;
    auto parsed = parser::SVGParser::ParseSVG(
        "<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 200 200'>"
        "<text id='t' x='20' y='80' font-size='20' font-kerning='none'>א\u05b0</text></svg>",
        warnings);
    ASSERT_THAT(parsed, ParseResultIs(_));
    auto document = std::move(parsed).result();
    const auto target = document.querySelector("#t");
    ASSERT_THAT(target, testing::Optional(_));
    auto& registry = document.registry();
    FontManager fonts(registry);
    auto backend = std::make_unique<BidiMarkEndpointBackend>();
    backend->reverseClusters = markFirst;
    TextEngine engine(fonts, registry, std::move(backend));
    const auto handle = target->unsafeEntityHandle();
    engine.prepareForElement(handle, warnings);
    ASSERT_THAT(engine.getNumberOfChars(handle), Eq(2));
    EXPECT_THAT(engine.getStartPositionOfChar(handle, 0), ::testing::Optional(Vector2Eq(30, 80)));
    EXPECT_THAT(engine.getEndPositionOfChar(handle, 0), ::testing::Optional(Vector2Eq(20, 80)));
    EXPECT_THAT(engine.getStartPositionOfChar(handle, 1), ::testing::Optional(Vector2Eq(30, 80)));
    EXPECT_THAT(engine.getComputedTextLength(handle), DoubleEq(10));
    const double inkLeft = markFirst ? -20 : -10;
    EXPECT_THAT(engine.getExtentOfChar(handle, 0),
                ::testing::Optional(BoxEq(Vector2Eq(inkLeft, 52), Vector2Eq(26, 80))));
  }
}

TEST(TextEngineTest, BidiNormalDirectedRealKerningMatchesPaintSplitAndHasANonzeroAdjustment) {
  Registry registry;
  FontManager fonts(registry);
  const auto font = LoadResvgFont(fonts, "NotoSans-Regular.ttf", "Bidi Font");
  ASSERT_THAT(static_cast<bool>(font), testing::IsTrue());
  auto backend = std::make_unique<TextBackendFull>(fonts, registry);
  TextBackend::ShapingContext context{0, 2};
  context.rightToLeft = true;
  const auto kerned = backend->shapeRunInContext(font, 64, "VA", context, 0, 2, false,
                                                 TextOrientation::Mixed, FontVariant::Normal, true);
  const auto unkerned = backend->shapeRunInContext(
      font, 64, "VA", context, 0, 2, false, TextOrientation::Mixed, FontVariant::Normal, false);
  ASSERT_THAT(kerned.glyphs, SizeIs(2));
  ASSERT_THAT(unkerned.glyphs, SizeIs(2));
  EXPECT_THAT(kerned.glyphs[0].xAdvance, Lt(unkerned.glyphs[0].xAdvance));
  TextEngine engine(fonts, registry, std::move(backend));
  auto params = MakeTextParams(64);
  params.fontFamilies = {RcString("Bidi Font")};
  const auto layout = [&](bool split) {
    components::ComputedTextComponent text;
    if (split) {
      text.spans.push_back(MakeSpan("\u202eV"));
      auto tail = MakeSpan("A\u202c");
      tail.startsNewChunk = false;
      text.spans.push_back(std::move(tail));
    } else {
      text.spans.push_back(MakeSpan("\u202eVA\u202c"));
    }
    std::vector<std::tuple<int, double, double>> result;
    for (const auto& run : engine.layout(text, params)) {
      for (const auto& glyph : run.glyphs) {
        result.emplace_back(glyph.glyphIndex, glyph.xPosition, glyph.xAdvance);
      }
    }
    std::sort(result.begin(), result.end(),
              [](const auto& a, const auto& b) { return std::get<1>(a) < std::get<1>(b); });
    // Cross-span pair adjustment may be represented before the next glyph rather than in advance.
    for (size_t index = 0; index + 1 < result.size(); ++index) {
      std::get<2>(result[index]) = std::get<1>(result[index + 1]) - std::get<1>(result[index]);
    }
    return result;
  };
  const auto whole = layout(false);
  ASSERT_THAT(whole, SizeIs(2));
  EXPECT_THAT(layout(true), testing::ContainerEq(whole));
}

TEST(TextEngineTest, SmallCapsSynthesisDoesNotLeakAcrossSimpleShapingRequests) {
  Registry registry;
  FontManager manager(registry);
  // MPLUS 1p has no smcp feature, so its small caps are synthesized.
  const FontHandle font = LoadResvgFont(manager, "MPLUS1p-Regular.ttf", "CapsFont");
  ASSERT_TRUE(static_cast<bool>(font));
  auto backend = std::make_unique<TextBackendSimple>(manager, registry);
  TextEngine engine(manager, registry, std::move(backend));
  for (FontSynthesisSmallCaps policy :
       {FontSynthesisSmallCaps::Auto, FontSynthesisSmallCaps::None, FontSynthesisSmallCaps::Auto}) {
    components::ComputedTextComponent text;
    auto span = MakeSpan("aA");
    span.fontVariant = FontVariant::SmallCaps;
    span.fontSynthesisSmallCaps = policy;
    text.spans.push_back(std::move(span));
    auto params = MakeTextParams(40);
    params.fontFamilies = {RcString("CapsFont")};
    const auto runs = engine.layout(text, params);
    ASSERT_THAT(runs, SizeIs(1));
    ASSERT_THAT(runs.front().glyphs, SizeIs(2));
    EXPECT_FLOAT_EQ(runs.front().glyphs[0].fontSizeScale,
                    policy == FontSynthesisSmallCaps::None ? 1.0f : 0.8f);
    EXPECT_FLOAT_EQ(runs.front().glyphs[1].fontSizeScale, 1.0f);
    EXPECT_EQ(runs.front().glyphs[0].cluster, 0u);
    EXPECT_EQ(runs.front().glyphs[1].cluster, 1u);
  }
}

TEST(TextEngineTest, SmallCapsSynthesisNoneRetainsRealOpenTypeSmallCaps) {
  Registry registry;
  FontManager manager(registry);
  const FontHandle font = LoadResvgFont(manager, "SourceSansPro-Regular.ttf", "NativeCaps");
  ASSERT_TRUE(static_cast<bool>(font));
  auto backend = std::make_unique<TextBackendFull>(manager, registry);
  const TextBackendFull& probe = *backend;
  ASSERT_TRUE(probe.hasSmallCapsFeature(font));
  const auto native = probe.shapeRun(font, 40, "a", 0, 1, false, FontVariant::SmallCaps, false);
  const auto normal = probe.shapeRun(font, 40, "a", 0, 1, false, FontVariant::Normal, false);
  ASSERT_THAT(native.glyphs, SizeIs(1));
  ASSERT_THAT(normal.glyphs, SizeIs(1));
  ASSERT_NE(native.glyphs[0].glyphIndex, normal.glyphs[0].glyphIndex);
  TextEngine engine(manager, registry, std::move(backend));
  components::ComputedTextComponent text;
  auto span = MakeSpan("a");
  span.fontVariant = FontVariant::SmallCaps;
  span.fontSynthesisSmallCaps = FontSynthesisSmallCaps::None;
  text.spans.push_back(std::move(span));
  auto params = MakeTextParams(40);
  params.fontFamilies = {RcString("NativeCaps")};
  const auto runs = engine.layout(text, params);
  ASSERT_THAT(runs, SizeIs(1));
  ASSERT_THAT(runs.front().glyphs, SizeIs(1));
  EXPECT_EQ(runs.front().glyphs[0].glyphIndex, native.glyphs[0].glyphIndex);
  EXPECT_FLOAT_EQ(runs.front().glyphs[0].fontSizeScale, 1.0f);
}

// Fallback items retain their resolved level's direction. Normal paragraph base zero leaves the
// outer parentheses left to right; an explicit RTL embedding reverses and mirrors them.
TEST(TextEngineTest, FallbackItemsUseResolvedDirectionsForNeutralMirroringAndVisualOrder) {
  Registry registry;
  FontManager fontManager(registry);
  const auto primary = LoadResvgFont(fontManager, "NotoSans-Regular.ttf", "Noto Sans");
  const auto fallback = LoadResvgFont(fontManager, "Amiri-Regular.ttf", "Amiri");
  ASSERT_THAT(static_cast<bool>(primary), testing::IsTrue());
  ASSERT_THAT(static_cast<bool>(fallback), testing::IsTrue());

  TextBackendFull direct(fontManager, registry);
  const auto missing = direct.shapeRun(primary, 20, "مر", 0, 4, false, FontVariant::Normal, false);
  const auto supported =
      direct.shapeRun(fallback, 20, "مر", 0, 4, false, FontVariant::Normal, false);
  ASSERT_THAT(missing.glyphs, SizeIs(2));
  EXPECT_THAT(missing.glyphs,
              Each(Field("glyphIndex", &TextBackend::ShapedGlyph::glyphIndex, Eq(0))));
  ASSERT_THAT(supported.glyphs, SizeIs(2));
  EXPECT_THAT(supported.glyphs,
              Each(Field("glyphIndex", &TextBackend::ShapedGlyph::glyphIndex, Gt(0))));

  const auto glyphIndexOf = [&](std::string_view utf8) {
    const auto runs = LayOutFull(registry, fontManager, utf8, {RcString("Noto Sans")});
    return runs.empty() || runs[0].glyphs.empty() ? 0 : runs[0].glyphs[0].glyphIndex;
  };
  const int openParen = glyphIndexOf("(");
  const int closeParen = glyphIndexOf(")");
  ASSERT_THAT(openParen, Gt(0));
  ASSERT_THAT(closeParen, Gt(0));
  ASSERT_THAT(openParen, Not(Eq(closeParen)));

  for (bool embedded : {false, true}) {
    SCOPED_TRACE(embedded);
    const std::string_view source = embedded ? "\u202b(مر)\u202c" : "(مر)";
    const auto runs = LayOutFull(registry, fontManager, source, {RcString("Noto Sans")});
    ASSERT_THAT(runs, ElementsAre(RunGlyphsAre(SizeIs(4))));
    std::vector<uint32_t> clusters;
    for (const TextGlyph& glyph : runs[0].glyphs) {
      clusters.push_back(glyph.cluster);
      EXPECT_THAT(glyph.glyphIndex, Gt(0));
    }
    if (embedded) {
      // RLE uses bytes 0-2; '(' starts at 3, meem at 4, reh at 6, ')' at 8, PDF at 9.
      EXPECT_THAT(clusters, ElementsAre(8u, 6u, 4u, 3u));
    } else {
      // Level-zero parentheses at bytes 0, 5 surround the reversed Arabic bytes 3, 1.
      EXPECT_THAT(clusters, ElementsAre(0u, 3u, 1u, 5u));
    }
    // In the embedding the leftmost logical ')' takes '(' glyph, and '(' takes ')' glyph.
    EXPECT_THAT(runs[0].glyphs,
                ElementsAre(GlyphIndexIs(openParen), _, _, GlyphIndexIs(closeParen)));
    EXPECT_THAT(GlyphFont(runs[0], runs[0].glyphs.front()), Eq(primary));
    EXPECT_THAT(GlyphFont(runs[0], runs[0].glyphs[1]), Eq(fallback));
    EXPECT_THAT(GlyphFont(runs[0], runs[0].glyphs[2]), Eq(fallback));
    EXPECT_THAT(GlyphFont(runs[0], runs[0].glyphs.back()), Eq(primary));
  }
}

TEST(TextEngineTest, BidiNormalMixedScriptBlankControlsUseTheSameShapingSourceAsSpaces) {
  Registry registry;
  FontManager fonts(registry);
  const auto primary = LoadResvgFont(fonts, "NotoSans-Regular.ttf", "Latin primary");
  const auto fallback = LoadResvgFont(fonts, "Amiri-Regular.ttf", "Arabic fallback");
  ASSERT_THAT(static_cast<bool>(primary), testing::IsTrue());
  ASSERT_THAT(static_cast<bool>(fallback), testing::IsTrue());
  const auto layout = [&](std::string_view source, WhiteSpace mode) {
    TextEngine engine(fonts, registry, std::make_unique<TextBackendFull>(fonts, registry));
    components::ComputedTextComponent text;
    auto span = MakeSpan(std::string(source));
    span.whiteSpace = mode;
    span.xList = {Lengthd(100)};
    span.yList = {Lengthd(100)};
    text.spans.push_back(std::move(span));
    auto params = MakeTextParams(20);
    params.fontFamilies = {RcString("Latin primary"), RcString("Arabic fallback")};
    return engine.layout(text, params);
  };
  const auto cells = [](const TextRun& run) {
    std::vector<std::tuple<uint32_t, int, FontHandle, double, double, double>> result;
    for (const auto& glyph : run.glyphs) {
      result.emplace_back(glyph.cluster, glyph.glyphIndex, GlyphFont(run, glyph), glyph.xPosition,
                          glyph.yPosition, glyph.xAdvance);
    }
    return result;
  };
  for (WhiteSpace mode : {WhiteSpace::Normal, WhiteSpace::Nowrap}) {
    const auto expected = layout("Aمر B", mode);
    ASSERT_THAT(expected, ElementsAre(RunGlyphsAre(SizeIs(5))));
    EXPECT_THAT(expected[0].glyphs, Each(GlyphIndexIs(Gt(0))));
    EXPECT_THAT(GlyphFont(expected[0], expected[0].glyphs[1]), Eq(fallback));
    EXPECT_THAT(GlyphFont(expected[0], expected[0].glyphs[2]), Eq(fallback));
    for (std::string_view source : {"Aمر\nB", "Aمر\tB"}) {
      SCOPED_TRACE(testing::Message() << static_cast<int>(mode) << ": " << source);
      const auto actual = layout(source, mode);
      ASSERT_THAT(actual, ElementsAre(RunGlyphsAre(SizeIs(5))));
      EXPECT_THAT(cells(actual[0]), testing::ElementsAreArray(cells(expected[0])));
    }
  }
}

TEST(TextEngineTest, BidiNormalLeadingControlPaintSpanKeepsTheFirstVisibleParagraphOrigin) {
  Registry registry;
  FontManager fonts(registry);
  const auto font = LoadResvgFont(fonts, "Amiri-Regular.ttf", "Arabic");
  ASSERT_THAT(static_cast<bool>(font), testing::IsTrue());
  TextEngine engine(fonts, registry, std::make_unique<TextBackendFull>(fonts, registry));
  components::ComputedTextComponent text;
  text.spans.push_back(MakeSpan("\u202b"));
  auto visible = MakeSpan("(مر)\u202c");
  visible.xList = {Lengthd(100)};
  visible.yList = {Lengthd(100)};
  text.spans.push_back(std::move(visible));
  auto params = MakeTextParams(20);
  params.fontFamilies = {RcString("Arabic")};
  const auto runs = engine.layout(text, params);
  ASSERT_THAT(runs, ElementsAre(RunGlyphsAre(IsEmpty()), RunGlyphsAre(SizeIs(4))));
  EXPECT_THAT(runs[1].glyphs, Each(GlyphIndexIs(Gt(0))));
  EXPECT_THAT(VisualClusters(runs), ElementsAre(5u, 3u, 1u, 0u));
  EXPECT_THAT(runs[1].glyphs, Each(Field("rightToLeft", &TextGlyph::rightToLeft, true)));
}

TEST(TextEngineTest, BidiNormalContinuationOriginOwnsItsLeadingEmbeddingControls) {
  Registry registry;
  FontManager fonts(registry);
  const auto primary = LoadResvgFont(fonts, "NotoSans-Regular.ttf", "Latin primary");
  const auto fallback = LoadResvgFont(fonts, "Amiri-Regular.ttf", "Arabic fallback");
  ASSERT_THAT(static_cast<bool>(primary), testing::IsTrue());
  ASSERT_THAT(static_cast<bool>(fallback), testing::IsTrue());
  TextBackendFull direct(fonts, registry);
  const auto prefix =
      direct.shapeRunNoKerning(primary, 20, "A", 0, 1, false, FontVariant::Normal, false);
  const auto open =
      direct.shapeRunNoKerning(primary, 20, "(", 0, 1, false, FontVariant::Normal, false);
  const auto close =
      direct.shapeRunNoKerning(primary, 20, ")", 0, 1, false, FontVariant::Normal, false);
  const auto joined =
      direct.shapeRunNoKerning(fallback, 20, "مر", 0, 4, false, FontVariant::Normal, false);
  ASSERT_THAT(joined.glyphs, SizeIs(2));
  ASSERT_THAT(joined.glyphs,
              Each(Field("glyphIndex", &TextBackend::ShapedGlyph::glyphIndex, Gt(0))));
  ASSERT_THAT(prefix.glyphs, SizeIs(1));
  ASSERT_THAT(open.glyphs, SizeIs(1));
  ASSERT_THAT(close.glyphs, SizeIs(1));
  ASSERT_THAT(prefix.glyphs[0].xAdvance, Gt(0));
  ASSERT_THAT(open.glyphs[0].glyphIndex, Gt(0));
  ASSERT_THAT(close.glyphs[0].glyphIndex, Gt(0));
  ASSERT_THAT(open.glyphs[0].glyphIndex, Not(Eq(close.glyphs[0].glyphIndex)));
  for (bool embedded : {false, true}) {
    for (int origin : {0, 1, 2, 3}) {
      SCOPED_TRACE(testing::Message() << embedded << ": " << origin);
      TextEngine engine(fonts, registry, std::make_unique<TextBackendFull>(fonts, registry));
      components::ComputedTextComponent text;
      auto first = MakeSpan("A");
      first.xList = {Lengthd(10)};
      first.yList = {Lengthd(20)};
      text.spans.push_back(std::move(first));
      auto continuation = MakeSpan(embedded ? "\u202b(مر)\u202c" : "(مر)");
      continuation.startsNewChunk = false;
      if (origin & 1) {
        continuation.xList = {Lengthd(100)};
      }
      if (origin & 2) {
        continuation.yList = {Lengthd(100)};
      }
      text.spans.push_back(std::move(continuation));
      auto params = MakeTextParams(20);
      params.fontFamilies = {RcString("Latin primary"), RcString("Arabic fallback")};
      params.fontKerning = FontKerning::None;
      const auto runs = engine.layout(text, params);
      ASSERT_THAT(runs, ElementsAre(RunGlyphsAre(SizeIs(1)), RunGlyphsAre(SizeIs(4))));
      EXPECT_THAT(runs[0].glyphs[0].xPosition, DoubleEq(10));
      EXPECT_THAT(runs[0].glyphs[0].yPosition, DoubleEq(20));
      const double expectedX = (origin & 1) ? 100 : 10 + prefix.glyphs[0].xAdvance;
      const double expectedY = (origin & 2) ? 100 : 20;
      EXPECT_THAT(runs[1].glyphs.front().xPosition, DoubleEq(expectedX));
      EXPECT_THAT(runs[1].glyphs.front().yPosition, DoubleEq(expectedY));
      EXPECT_THAT(runs[1].glyphs.back().yPosition, DoubleEq(expectedY));
      EXPECT_THAT(runs[1].glyphs[1].yPosition, DoubleEq(expectedY + joined.glyphs[0].yOffset));
      EXPECT_THAT(runs[1].glyphs[2].yPosition, DoubleEq(expectedY + joined.glyphs[1].yOffset));
      const std::vector<TextRun> tail{runs[1]};
      if (embedded) {
        EXPECT_THAT(VisualClusters(tail), ElementsAre(8u, 6u, 4u, 3u));
      } else {
        EXPECT_THAT(VisualClusters(tail), ElementsAre(0u, 3u, 1u, 5u));
      }
      EXPECT_THAT(runs[1].glyphs,
                  ElementsAre(GlyphIndexIs(open.glyphs[0].glyphIndex), GlyphIndexIs(Gt(0)),
                              GlyphIndexIs(Gt(0)), GlyphIndexIs(close.glyphs[0].glyphIndex)));
      EXPECT_THAT(GlyphFont(runs[1], runs[1].glyphs.front()), Eq(primary));
      EXPECT_THAT(GlyphFont(runs[1], runs[1].glyphs[1]), Eq(fallback));
      EXPECT_THAT(GlyphFont(runs[1], runs[1].glyphs[2]), Eq(fallback));
      EXPECT_THAT(GlyphFont(runs[1], runs[1].glyphs.back()), Eq(primary));
      EXPECT_THAT(runs[1].glyphs.front().rightToLeft, Eq(embedded));
      EXPECT_THAT(runs[1].glyphs.back().rightToLeft, Eq(embedded));
    }
  }
}

// Shaping each fallback item in its chunk's context must not rescan the whole chunk per item: a
// chunk that alternates faces on every character detects its context's direction and script once.
TEST(TextEngineTest, AlternatingFallbackChunkDetectsItsContextOnce) {
  for (const int repeats : {50, 200}) {
    SCOPED_TRACE(testing::Message() << "repeats=" << repeats);
    Registry registry;
    FontManager fontManager(registry);
    ASSERT_TRUE(static_cast<bool>(LoadResvgFont(fontManager, "NotoSans-Regular.ttf", "Noto Sans")));
    ASSERT_TRUE(static_cast<bool>(LoadResvgFont(fontManager, "MPLUS1p-Regular.ttf", "Mplus 1p")));
    auto backend = std::make_unique<TextBackendFull>(fontManager, registry);
    const TextBackendFull& probe = *backend;
    TextEngine engine(fontManager, registry, std::move(backend));

    std::string text;
    for (int index = 0; index < repeats; ++index) {
      text += "a\xE6\x97\xA5";  // a, then a CJK character only the fallback face covers
    }
    components::ComputedTextComponent computed;
    computed.spans.push_back(MakeSpan(text));
    TextLayoutParams params = MakeTextParams(20.0);
    params.fontFamilies = {RcString("Noto Sans")};
    const auto runs = engine.layout(computed, params);
    ASSERT_THAT(runs, ElementsAre(RunGlyphsAre(SizeIs(static_cast<size_t>(2 * repeats)))));
    EXPECT_THAT(probe.detectedContextBytesForTesting(), testing::Le(text.size()));
  }
}

// European digits in a right-to-left chunk keep their left-to-right order when they fall in a
// different face's item than the Arabic word.
TEST(TextEngineTest, DigitsInRightToLeftFallbackChunkKeepLeftToRightOrder) {
  Registry registry;
  FontManager fontManager(registry);
  ASSERT_TRUE(static_cast<bool>(LoadResvgFont(fontManager, "NotoSans-Regular.ttf", "Noto Sans")));
  ASSERT_TRUE(static_cast<bool>(LoadResvgFont(fontManager, "Amiri-Regular.ttf", "Amiri")));

  // Meem at byte 0, reh at 2, space at 4, "1" at 5, "2" at 6.
  const auto runs =
      LayOutFull(registry, fontManager, "\xD9\x85\xD8\xB1 12", {RcString("Noto Sans")});
  ASSERT_THAT(runs, SizeIs(1));
  std::optional<double> one;
  std::optional<double> two;
  for (const TextGlyph& glyph : runs[0].glyphs) {
    if (glyph.cluster == 5) {
      one = glyph.xPosition;
    } else if (glyph.cluster == 6) {
      two = glyph.xPosition;
    }
  }
  ASSERT_THAT(one, testing::Optional(_));
  ASSERT_THAT(two, testing::Optional(_));
  EXPECT_THAT(*one, Lt(*two));
}

// Per-character positions split right-to-left text into one-codepoint chunks, each shaped left to
// right on its own. A chunk that falls back whole to another face is shaped the same way as when
// that face is the span's own.
TEST(TextEngineTest, OneCodepointFallbackChunkShapesLikeThePrimaryFace) {
  Registry registry;
  FontManager fontManager(registry);
  ASSERT_TRUE(static_cast<bool>(LoadResvgFont(fontManager, "NotoSans-Regular.ttf", "Noto Sans")));
  ASSERT_TRUE(static_cast<bool>(LoadResvgFont(fontManager, "Amiri-Regular.ttf", "Amiri")));

  const auto layOut = [&](const char* family) {
    TextEngine engine(fontManager, registry,
                      std::make_unique<TextBackendFull>(fontManager, registry));
    components::ComputedTextComponent text;
    auto span = MakeSpan("\xD9\x87\xD8\xA7\xD9\x84\xD9\x88");  // four Arabic letters
    for (const double x : {10.0, 50.0, 90.0, 130.0}) {
      span.xList.push_back(Lengthd(x, Lengthd::Unit::None));
    }
    span.yList.push_back(Lengthd(100.0, Lengthd::Unit::None));
    text.spans.push_back(std::move(span));
    TextLayoutParams params = MakeTextParams(40.0);
    params.fontFamilies = {RcString(family)};
    std::vector<std::tuple<int, double, double>> glyphs;
    for (const TextRun& run : engine.layout(text, params)) {
      for (const TextGlyph& glyph : run.glyphs) {
        glyphs.emplace_back(glyph.glyphIndex, glyph.xPosition, glyph.xAdvance);
      }
    }
    return glyphs;
  };

  const auto primary = layOut("Amiri");
  ASSERT_THAT(primary, SizeIs(4));
  EXPECT_THAT(layOut("Noto Sans"), testing::ContainerEq(primary));
}

std::vector<TextGlyph> LayoutEmergencyFull(Registry& registry, FontManager& fonts,
                                           std::string_view text, std::string_view family,
                                           double measure, OverflowWrap policy,
                                           WhiteSpace whiteSpace = WhiteSpace::Normal,
                                           FontHandle* drawingFace = nullptr) {
  TextEngine engine(fonts, registry, std::make_unique<TextBackendFull>(fonts, registry));
  components::ComputedTextComponent component;
  auto span = MakeSpan(std::string(text));
  span.overflowWrap = policy;
  span.whiteSpace = whiteSpace;
  component.spans.push_back(std::move(span));
  auto params = MakeTextParams(40);
  params.fontFamilies = {RcString(family)};
  params.inlineSizePx = measure;
  const auto runs = engine.layout(component, params);
  EXPECT_THAT(runs, SizeIs(1));
  if (drawingFace && !runs.empty()) {
    *drawingFace = runs.front().font;
  }
  return runs.empty() ? std::vector<TextGlyph>() : runs.front().glyphs;
}

std::vector<std::pair<int, uint32_t>> EmergencyGlyphIdentities(
    const std::vector<TextGlyph>& glyphs) {
  std::vector<std::pair<int, uint32_t>> result;
  for (const auto& glyph : glyphs) {
    result.emplace_back(glyph.glyphIndex, glyph.cluster);
  }
  return result;
}

TEST(TextEngineTest, OverflowWrapContextFragmentsRecordActualBackendProgression) {
  Registry registry;
  FontManager fonts(registry);
  const auto face = LoadResvgFont(fonts, "Amiri-Regular.ttf", "Emergency Arabic");
  ASSERT_THAT(face, Not(testing::Eq(FontHandle{})));
  TextBackendFull backend(fonts, registry);
  const std::string word = "سسس";
  const auto alone = backend.shapeRun(face, 40, word, 2, 2, false, FontVariant::Normal, false);
  const TextBackend::ShapingContext context{0, word.size()};
  const auto fragment = backend.shapeRunInContext(
      face, 40, word, context, 2, 2, false, TextOrientation::Mixed, FontVariant::Normal, true);
  ASSERT_THAT(alone.glyphs, SizeIs(1));
  ASSERT_THAT(fragment.glyphs, SizeIs(1));
  EXPECT_THAT(alone.backward, testing::Optional(false));
  EXPECT_THAT(fragment.backward, testing::Optional(true));
  EXPECT_THAT(fragment.glyphs[0].glyphIndex, Not(testing::Eq(alone.glyphs[0].glyphIndex)));
}

TEST(TextEngineTest, OverflowWrapAnalysisAdmitsAllSmallCapsFeatureOverrides) {
  Registry registry;
  FontManager fonts(registry);
  const auto face = LoadResvgFont(fonts, "SourceSansPro-Regular.ttf", "Emergency Native Caps");
  ASSERT_THAT(face, Not(testing::Eq(FontHandle{})));
  TextBackendFull backend(fonts, registry);
  ASSERT_THAT(backend.hasSmallCapsFeature(face), testing::Eq(true));
  const auto normal = backend.shapeRun(face, 40, "abc", 0, 1, false, FontVariant::SmallCaps, false);
  TextBackend::ShapingContext context{0, 3, TextBackend::ShapingContext::Detected{}};
  context.suppressOptionalSubstitutions = true;
  context.suppressRligForAnalysis = true;
  TextBackend::ShapingContext::WorkBudget budget{1024, 4};
  context.work = &budget;
  const auto analysis = backend.shapeRunInContext(
      face, 40, "abc", context, 0, 1, false, TextOrientation::Mixed, FontVariant::SmallCaps, false);
  ASSERT_THAT(normal.glyphs, SizeIs(1));
  ASSERT_THAT(analysis.glyphs, SizeIs(1));
  EXPECT_THAT(analysis.glyphs[0].glyphIndex, testing::Eq(normal.glyphs[0].glyphIndex));
  EXPECT_THAT(budget.calls, testing::Eq(3u));
  EXPECT_THAT(budget.rejected, testing::Eq(false));
}

TEST(TextEngineTest, OverflowWrapSplitsVerifiedOptionalLigaturesAndPreservesFittingWords) {
  Registry registry;
  FontManager fonts(registry);
  const auto face = LoadResvgFont(fonts, "NotoSerif-Regular.ttf", "Emergency Latin");
  ASSERT_THAT(face, Not(testing::Eq(FontHandle{})));
  TextBackendFull backend(fonts, registry);
  for (const char* text : {"ffi", "ffl"}) {
    SCOPED_TRACE(text);
    const auto original = backend.shapeRun(face, 40, text, 0, 3, false, FontVariant::Normal, false);
    ASSERT_THAT(original.glyphs, SizeIs(1));
    ASSERT_THAT(original.glyphs[0].glyphIndex, Gt(0));
    const double measure = original.glyphs[0].xAdvance * 0.6;
    const auto fitting =
        LayoutEmergencyFull(registry, fonts, text, "Emergency Latin", 1000, OverflowWrap::Anywhere);
    ASSERT_THAT(fitting, SizeIs(1));
    EXPECT_THAT(fitting[0].glyphIndex, testing::Eq(original.glyphs[0].glyphIndex));
    const auto wrapped = LayoutEmergencyFull(registry, fonts, text, "Emergency Latin", measure,
                                             OverflowWrap::Anywhere);
    ASSERT_THAT(wrapped.size(), Gt(1u));
    EXPECT_THAT(wrapped.back().yPosition, Gt(wrapped.front().yPosition));
    EXPECT_THAT(wrapped.back().cluster, testing::Eq(2u));
  }
}

TEST(TextEngineTest, OverflowWrapSplitsLigatureThatContinuesAWordAcrossSpans) {
  // A styled span that continues a word owns part of that word's overflow: its ligature exposes
  // typographic units even though the span alone fits the measure.
  Registry registry;
  FontManager fonts(registry);
  const auto face = LoadResvgFont(fonts, "NotoSerif-Regular.ttf", "Emergency Latin");
  ASSERT_THAT(face, Not(testing::Eq(FontHandle{})));
  TextBackendFull backend(fonts, registry);
  const auto letter = backend.shapeRun(face, 40, "A", 0, 1, false, FontVariant::Normal, false);
  const auto ffi = backend.shapeRun(face, 40, "ffi", 0, 3, false, FontVariant::Normal, false);
  ASSERT_THAT(letter.glyphs, SizeIs(1));
  ASSERT_THAT(ffi.glyphs, SizeIs(1));
  TextEngine engine(fonts, registry, std::make_unique<TextBackendFull>(fonts, registry));
  components::ComputedTextComponent component;
  auto first = MakeSpan("A");
  first.overflowWrap = OverflowWrap::Anywhere;
  auto second = MakeSpan("ffi");
  second.startsNewChunk = false;
  second.overflowWrap = OverflowWrap::Anywhere;
  component.spans.push_back(std::move(first));
  component.spans.push_back(std::move(second));
  auto params = MakeTextParams(40);
  params.fontFamilies = {RcString("Emergency Latin")};
  params.inlineSizePx = letter.glyphs[0].xAdvance + ffi.glyphs[0].xAdvance * 0.6;
  const auto runs = engine.layout(component, params);
  ASSERT_THAT(runs, SizeIs(2));
  ASSERT_THAT(runs[0].glyphs, SizeIs(1));
  EXPECT_THAT(runs[1].glyphs.size(), Gt(1u));
  ASSERT_THAT(runs[1].glyphs, Not(testing::IsEmpty()));
  EXPECT_THAT(runs[1].glyphs.front().yPosition,
              testing::DoubleNear(runs[0].glyphs.front().yPosition, 1e-5));
  EXPECT_THAT(runs[1].glyphs.back().yPosition, Gt(runs[0].glyphs.front().yPosition));
}

TEST(TextEngineTest, OverflowWrapPreservesFittingLigatureBeforeAnOversizedNeighbor) {
  Registry registry;
  FontManager fonts(registry);
  const auto face = LoadResvgFont(fonts, "NotoSerif-Regular.ttf", "Emergency Latin");
  ASSERT_THAT(face, Not(testing::Eq(FontHandle{})));
  TextBackendFull backend(fonts, registry);
  const auto fi = backend.shapeRun(face, 40, "fi", 0, 2, false, FontVariant::Normal, false);
  const auto ffi = backend.shapeRun(face, 40, "ffi", 0, 3, false, FontVariant::Normal, false);
  ASSERT_THAT(fi.glyphs, SizeIs(1));
  ASSERT_THAT(ffi.glyphs, SizeIs(1));
  ASSERT_THAT(ffi.glyphs[0].xAdvance, Gt(fi.glyphs[0].xAdvance));
  const double measure = (fi.glyphs[0].xAdvance + ffi.glyphs[0].xAdvance) * 0.5;
  const auto wrapped = LayoutEmergencyFull(registry, fonts, "fi ffi", "Emergency Latin", measure,
                                           OverflowWrap::Anywhere);
  ASSERT_THAT(wrapped.size(), Gt(3u));
  EXPECT_THAT(wrapped.front().glyphIndex, testing::Eq(fi.glyphs[0].glyphIndex));
  EXPECT_THAT(wrapped.front().cluster, testing::Eq(0u));
  EXPECT_THAT(wrapped.back().yPosition, Gt(wrapped.front().yPosition));
}

std::vector<std::pair<int, uint32_t>> LogicalEmergencyGlyphIdentities(
    const std::vector<TextGlyph>& glyphs) {
  auto result = EmergencyGlyphIdentities(glyphs);
  std::stable_sort(result.begin(), result.end(),
                   [](const auto& lhs, const auto& rhs) { return lhs.second < rhs.second; });
  return result;
}

std::optional<double> EmergencyBaselineAtCluster(const std::vector<TextGlyph>& glyphs,
                                                 uint32_t cluster) {
  const auto found = std::find_if(glyphs.begin(), glyphs.end(), [cluster](const TextGlyph& glyph) {
    return glyph.cluster == cluster;
  });
  return found == glyphs.end() ? std::nullopt : std::optional<double>(found->yPosition);
}

TEST(TextEngineTest, OverflowWrapFallbackRetainsArabicJoiningAndLogicalPrefix) {
  Registry registry;
  FontManager fonts(registry);
  ASSERT_THAT(LoadResvgFont(fonts, "NotoSans-Regular.ttf", "Emergency Primary"),
              Not(testing::Eq(FontHandle{})));
  const auto fallback = LoadResvgFont(fonts, "Amiri-Regular.ttf", "Emergency Arabic");
  ASSERT_THAT(fallback, Not(testing::Eq(FontHandle{})));
  const std::string word = "نوشتن";
  const auto whole =
      LayoutEmergencyFull(registry, fonts, word, "Emergency Primary", 1000, OverflowWrap::Normal);
  const auto wrapped =
      LayoutEmergencyFull(registry, fonts, word, "Emergency Primary", 25, OverflowWrap::Anywhere);
  ASSERT_THAT(wrapped, SizeIs(whole.size()));
  EXPECT_THAT(wrapped, Each(Field("font", &TextGlyph::font, testing::Eq(fallback))));
  EXPECT_THAT(LogicalEmergencyGlyphIdentities(wrapped),
              testing::ContainerEq(LogicalEmergencyGlyphIdentities(whole)));
  EXPECT_THAT(EmergencyBaselineAtCluster(wrapped, 0),
              testing::Optional(DoubleNear(wrapped.front().yPosition, 1e-5)));
  EXPECT_THAT(EmergencyBaselineAtCluster(wrapped, 8),
              testing::Optional(Gt(wrapped.front().yPosition)));
}

TEST(TextEngineTest, OverflowWrapArabicJoiningRetainsWholeWordForms) {
  Registry registry;
  FontManager fonts(registry);
  const auto face = LoadResvgFont(fonts, "Amiri-Regular.ttf", "Emergency Arabic");
  ASSERT_THAT(face, Not(testing::Eq(FontHandle{})));
  const std::string word = "نوشتن";
  const auto whole =
      LayoutEmergencyFull(registry, fonts, word, "Emergency Arabic", 1000, OverflowWrap::Normal);
  ASSERT_THAT(whole.size(), Gt(2u));
  double measure = 0;
  for (const auto& glyph : whole) {
    measure = std::max(measure, glyph.xAdvance);
  }
  const auto wrapped = LayoutEmergencyFull(registry, fonts, word, "Emergency Arabic", measure,
                                           OverflowWrap::Anywhere);
  EXPECT_THAT(LogicalEmergencyGlyphIdentities(wrapped),
              testing::ContainerEq(LogicalEmergencyGlyphIdentities(whole)));
  ASSERT_THAT(wrapped, SizeIs(whole.size()));
  EXPECT_THAT(wrapped.back().yPosition, Gt(wrapped.front().yPosition));
  const auto prefix = EmergencyBaselineAtCluster(wrapped, 0);
  const auto suffix = EmergencyBaselineAtCluster(wrapped, 8);
  ASSERT_THAT(prefix, testing::Optional(_));
  ASSERT_THAT(suffix, testing::Optional(_));
  EXPECT_THAT(*prefix, DoubleNear(wrapped.front().yPosition, 1e-5));
  EXPECT_THAT(*suffix, Gt(*prefix));
  for (size_t index = 1; index < wrapped.size(); ++index) {
    if (wrapped[index].yPosition == wrapped[index - 1].yPosition) {
      EXPECT_THAT(wrapped[index].cluster, testing::Le(wrapped[index - 1].cluster));
    }
  }
}

double EmergencyAnchorCoordinate(TextAnchor anchor, double minimum, double maximum) {
  switch (anchor) {
    case TextAnchor::Start: return minimum;
    case TextAnchor::Middle: return minimum * 0.5 + maximum * 0.5;
    case TextAnchor::End: return maximum;
  }
  return minimum;
}

void CheckRtlEmergencyCoordinates(TextAnchor anchor) {
  Registry registry;
  FontManager fonts(registry);
  const auto face = LoadResvgFont(fonts, "Amiri-Regular.ttf", "Emergency Arabic");
  ASSERT_THAT(face, Not(testing::Eq(FontHandle{})));
  TextEngine engine(fonts, registry, std::make_unique<TextBackendFull>(fonts, registry));
  components::ComputedTextComponent text;
  auto span = MakeSpan("نوشتن");
  span.overflowWrap = OverflowWrap::Anywhere;
  span.textAnchor = anchor;
  span.xList.push_back(Lengthd(50));
  span.yList.push_back(Lengthd(70));
  span.dxList.push_back(Lengthd(5));
  span.dyList.push_back(Lengthd(7));
  span.rotateList = {5, 20, 35, 50, 65};
  text.spans.push_back(std::move(span));
  auto params = MakeTextParams(40);
  params.fontFamilies = {RcString("Emergency Arabic")};
  params.inlineSizePx = 30;
  const auto runs = engine.layout(text, params);
  ASSERT_THAT(runs, SizeIs(1));
  ASSERT_THAT(runs[0].font, testing::Eq(face));
  const auto& glyphs = runs[0].glyphs;
  ASSERT_THAT(glyphs, SizeIs(5));
  const auto metrics = engine.fontVMetrics(face);
  const double height =
      (metrics.ascent - metrics.descent + metrics.lineGap) * engine.scaleForEmToPixels(face, 40);
  size_t line = 0;
  double baseline = 77;
  double minimum = glyphs.front().xPosition;
  double maximum = minimum;
  for (size_t index = 0; index < glyphs.size(); ++index) {
    const auto& glyph = glyphs[index];
    if (glyph.yPosition != baseline) {
      EXPECT_THAT(EmergencyAnchorCoordinate(anchor, minimum, maximum), DoubleNear(55, 1e-5));
      ++line;
      baseline = glyph.yPosition;
      minimum = glyph.xPosition;
      maximum = minimum;
    } else if (index != 0) {
      EXPECT_THAT(glyph.xPosition - glyphs[index - 1].xPosition,
                  DoubleNear(glyphs[index - 1].xAdvance, 1e-5));
    }
    EXPECT_THAT(glyph.yPosition, DoubleNear(77 + static_cast<double>(line) * height, 1e-5));
    EXPECT_THAT(glyph.rotateDegrees, DoubleNear(5 + 15 * (glyph.cluster / 2), 1e-5));
    minimum = std::min(minimum, glyph.xPosition);
    maximum = std::max(maximum, glyph.xPosition + glyph.xAdvance);
  }
  EXPECT_THAT(EmergencyAnchorCoordinate(anchor, minimum, maximum), DoubleNear(55, 1e-5));
  EXPECT_THAT(line, Gt(0u));
  EXPECT_THAT(EmergencyBaselineAtCluster(glyphs, 0), testing::Optional(DoubleNear(77, 1e-5)));
}

TEST(TextEngineTest, OverflowWrapRtlCoordinatesRetainSvgListsAndPerLineAnchors) {
  for (TextAnchor anchor : {TextAnchor::Start, TextAnchor::Middle, TextAnchor::End}) {
    SCOPED_TRACE(anchor);
    CheckRtlEmergencyCoordinates(anchor);
  }
}

std::optional<TextGlyph> EmergencyGlyphAtCluster(const std::vector<TextGlyph>& glyphs,
                                                 uint32_t cluster) {
  const auto found = std::find_if(glyphs.begin(), glyphs.end(), [cluster](const auto& glyph) {
    return glyph.cluster == cluster;
  });
  return found == glyphs.end() ? std::nullopt : std::optional<TextGlyph>(*found);
}

TEST(TextEngineTest, OverflowWrapRtlPrefixWordPrecedesEmergencyLines) {
  Registry registry;
  FontManager fonts(registry);
  ASSERT_THAT(LoadResvgFont(fonts, "Amiri-Regular.ttf", "Emergency Arabic"),
              Not(testing::Eq(FontHandle{})));
  const auto glyphs = LayoutEmergencyFull(registry, fonts, "ا نوشتن ا", "Emergency Arabic", 20,
                                          OverflowWrap::Anywhere);
  ASSERT_THAT(glyphs, Not(IsEmpty()));
  const auto prefix = EmergencyBaselineAtCluster(glyphs, 0);
  const auto word = EmergencyBaselineAtCluster(glyphs, 3);
  const auto suffix = EmergencyBaselineAtCluster(glyphs, 14);
  ASSERT_THAT(prefix, testing::Optional(_));
  ASSERT_THAT(word, testing::Optional(_));
  ASSERT_THAT(suffix, testing::Optional(_));
  EXPECT_THAT(*prefix, DoubleNear(glyphs.front().yPosition, 1e-5));
  EXPECT_THAT(*word, Gt(*prefix));
  EXPECT_THAT(*suffix, Gt(*word));
  EXPECT_THAT(EmergencyGlyphAtCluster(glyphs, 2),
              testing::Optional(Field("xAdvance", &TextGlyph::xAdvance, DoubleEq(0))));
  EXPECT_THAT(EmergencyGlyphAtCluster(glyphs, 13),
              testing::Optional(Field("xAdvance", &TextGlyph::xAdvance, DoubleEq(0))));
}

TEST(TextEngineTest, OverflowWrapRtlPreWrapHangsSourceEndSpacesBeforeVisualContent) {
  Registry registry;
  FontManager fonts(registry);
  ASSERT_THAT(LoadResvgFont(fonts, "Amiri-Regular.ttf", "Emergency Arabic"),
              Not(testing::Eq(FontHandle{})));
  const auto glyphs = LayoutEmergencyFull(registry, fonts, "ا نوشتن", "Emergency Arabic", 20,
                                          OverflowWrap::Anywhere, WhiteSpace::PreWrap);
  const auto prefix = EmergencyGlyphAtCluster(glyphs, 0);
  const auto space = EmergencyGlyphAtCluster(glyphs, 2);
  ASSERT_THAT(prefix, testing::Optional(_));
  ASSERT_THAT(space, testing::Optional(_));
  EXPECT_THAT(prefix->xPosition, DoubleNear(0, 1e-5));
  EXPECT_THAT(space->xAdvance, Gt(0));
  EXPECT_THAT(space->xPosition + space->xAdvance, DoubleNear(prefix->xPosition, 1e-5));
  EXPECT_THAT(space->yPosition, DoubleNear(prefix->yPosition, 1e-5));
  EXPECT_THAT(EmergencyBaselineAtCluster(glyphs, 3), testing::Optional(Gt(prefix->yPosition)));
}

TEST(TextEngineTest, OverflowWrapRtlPreWrapConditionallyHangsOnlyOverflowingEndSpace) {
  Registry registry;
  FontManager fonts(registry);
  const auto face = LoadResvgFont(fonts, "Amiri-Regular.ttf", "Emergency Arabic");
  ASSERT_THAT(face, Not(testing::Eq(FontHandle{})));
  TextBackendFull backend(fonts, registry);
  const auto pair = backend.shapeRun(face, 40, "لا", 0, 4, false, FontVariant::Normal, false);
  const auto blank = backend.shapeRun(face, 40, " ", 0, 1, false, FontVariant::Normal, false);
  ASSERT_THAT(pair.glyphs, SizeIs(2));
  ASSERT_THAT(blank.glyphs, SizeIs(1));
  const double spaceWidth = blank.glyphs[0].xAdvance;
  const double measure = pair.glyphs[0].xAdvance + pair.glyphs[1].xAdvance + spaceWidth * 1.5;
  const auto glyphs = LayoutEmergencyFull(registry, fonts, "ننننن لا  ", "Emergency Arabic",
                                          measure, OverflowWrap::Anywhere, WhiteSpace::PreWrap);
  const auto fitting = EmergencyGlyphAtCluster(glyphs, 15);
  const auto hanging = EmergencyGlyphAtCluster(glyphs, 16);
  const auto alef = EmergencyGlyphAtCluster(glyphs, 13);
  ASSERT_THAT(fitting, testing::Optional(_));
  ASSERT_THAT(hanging, testing::Optional(_));
  ASSERT_THAT(alef, testing::Optional(_));
  EXPECT_THAT(fitting->xAdvance, DoubleNear(spaceWidth, 1e-5));
  EXPECT_THAT(hanging->xAdvance, DoubleNear(spaceWidth, 1e-5));
  EXPECT_THAT(fitting->xPosition, DoubleNear(0, 1e-5));
  EXPECT_THAT(hanging->xPosition, DoubleNear(-spaceWidth, 1e-5));
  EXPECT_THAT(alef->xPosition, DoubleNear(spaceWidth, 1e-5));
  EXPECT_THAT(hanging->yPosition, DoubleNear(alef->yPosition, 1e-5));
}

TEST(TextEngineTest, OverflowWrapRetainsRequiredArabicLigaturesAndIndicSyllables) {
  struct Case {
    const char* font;
    const char* family;
    const char* text;
  };
  const Case cases[] = {{"Amiri-Regular.ttf", "Emergency Arabic", "لا"},
                        {"Amiri-Regular.ttf", "Emergency Arabic", "لَأ"},
                        {"Amiri-Regular.ttf", "Emergency Arabic", "ل\u061cا"},
                        {"NotoSansDevanagari-Regular.ttf", "Emergency Indic", "क्षि"}};
  for (const auto& item : cases) {
    SCOPED_TRACE(item.family);
    Registry registry;
    FontManager fonts(registry);
    const auto face = LoadResvgFont(fonts, item.font, item.family);
    ASSERT_THAT(face, Not(testing::Eq(FontHandle{})));
    TextBackendFull probe(fonts, registry);
    const auto original = probe.shapeRun(face, 40, item.text, 0, std::string_view(item.text).size(),
                                         false, FontVariant::Normal, false);
    SCOPED_TRACE(testing::PrintToString(original.glyphs));
    const auto whole =
        LayoutEmergencyFull(registry, fonts, item.text, item.family, 1000, OverflowWrap::Normal);
    ASSERT_THAT(whole, Not(IsEmpty()));
    const auto wrapped =
        LayoutEmergencyFull(registry, fonts, item.text, item.family, 1, OverflowWrap::Anywhere);
    EXPECT_THAT(EmergencyGlyphIdentities(wrapped),
                testing::ContainerEq(EmergencyGlyphIdentities(whole)));
    ASSERT_THAT(wrapped, SizeIs(whole.size()));
    for (size_t index = 0; index < whole.size(); ++index) {
      EXPECT_THAT(wrapped[index].yPosition, DoubleNear(whole[index].yPosition, 1e-5));
    }
  }
}

TEST(TextEngineTest, OverflowWrapRetainsExistingSeparateSpanArabicShaping) {
  Registry registry;
  FontManager fonts(registry);
  const auto face = LoadResvgFont(fonts, "Amiri-Regular.ttf", "Emergency Arabic");
  ASSERT_THAT(face, Not(testing::Eq(FontHandle{})));
  TextEngine engine(fonts, registry, std::make_unique<TextBackendFull>(fonts, registry));
  components::ComputedTextComponent text;
  text.spans = {MakeSpan("ل"), MakeSpan("ا")};
  text.spans[1].startsNewChunk = false;
  auto params = MakeTextParams(40);
  params.fontFamilies = {RcString("Emergency Arabic")};
  params.inlineSizePx = 1;
  const auto normal = engine.layout(text, params);
  ASSERT_THAT(normal, SizeIs(2));
  text.spans[0].overflowWrap = OverflowWrap::Anywhere;
  text.spans[1].overflowWrap = OverflowWrap::Anywhere;
  const auto wrapped = engine.layout(text, params);
  ASSERT_THAT(wrapped, SizeIs(2));
  for (size_t index = 0; index < 2; ++index) {
    ASSERT_THAT(normal[index].glyphs, SizeIs(1));
    ASSERT_THAT(wrapped[index].glyphs, SizeIs(1));
    EXPECT_THAT(wrapped[index].font, testing::Eq(face));
    EXPECT_THAT(wrapped[index].glyphs[0].glyphIndex,
                testing::Eq(normal[index].glyphs[0].glyphIndex));
    const std::string key = "span_" + std::to_string(index);
    testing::Test::RecordProperty(key + "_original_glyph",
                                  std::to_string(normal[index].glyphs[0].glyphIndex));
    testing::Test::RecordProperty(key + "_wrapped_glyph",
                                  std::to_string(wrapped[index].glyphs[0].glyphIndex));
    testing::Test::RecordProperty(key + "_wrapped_baseline",
                                  std::to_string(wrapped[index].glyphs[0].yPosition));
  }
  EXPECT_THAT(wrapped[1].glyphs[0].yPosition, Gt(wrapped[0].glyphs[0].yPosition));
}

TEST(TextEngineTest, OverflowWrapRetainsRealEmojiGraphemes) {
  Registry registry;
  FontManager fonts(registry);
  const auto face = LoadResvgFont(fonts, "NotoColorEmoji.ttf", "Emergency Emoji");
  ASSERT_THAT(face, Not(testing::Eq(FontHandle{})));
  for (const char* unit : {"👩\u200d💻", "👍🏽", "🇺🇸", "❤️"}) {
    SCOPED_TRACE(unit);
    const std::string text = std::string(unit) + "😁";
    FontHandle drawingFace;
    const auto whole = LayoutEmergencyFull(registry, fonts, text, "Emergency Emoji", 1000,
                                           OverflowWrap::Normal, WhiteSpace::Normal, &drawingFace);
    ASSERT_THAT(whole, SizeIs(2));
    EXPECT_THAT(drawingFace, testing::Eq(face));
    for (const auto& glyph : whole) {
      EXPECT_THAT(glyph.font ? glyph.font : drawingFace, testing::Eq(face));
    }
    const auto wrapped =
        LayoutEmergencyFull(registry, fonts, text, "Emergency Emoji", 1, OverflowWrap::Anywhere);
    EXPECT_THAT(EmergencyGlyphIdentities(wrapped),
                testing::ContainerEq(EmergencyGlyphIdentities(whole)));
    ASSERT_THAT(wrapped, SizeIs(2));
    EXPECT_THAT(wrapped[1].cluster, testing::Eq(std::string_view(unit).size()));
    EXPECT_THAT(wrapped[1].yPosition, Gt(wrapped[0].yPosition));
  }
}

TEST(TextEngineTest, OverflowWrapBoundsContextAndFragmentWorkForManyLigatures) {
  Registry registry;
  FontManager fonts(registry);
  const auto face = LoadResvgFont(fonts, "NotoSerif-Regular.ttf", "Emergency Latin");
  ASSERT_THAT(face, Not(testing::Eq(FontHandle{})));
  auto backend = std::make_unique<TextBackendFull>(fonts, registry);
  const auto& probe = *backend;
  TextEngine engine(fonts, registry, std::move(backend));
  std::string source;
  for (size_t index = 0; index < 100; ++index) {
    source += "ffi";
  }
  components::ComputedTextComponent text;
  auto span = MakeSpan(source);
  span.overflowWrap = OverflowWrap::Anywhere;
  text.spans.push_back(std::move(span));
  auto params = MakeTextParams(40);
  params.fontFamilies = {RcString("Emergency Latin")};
  params.inlineSizePx = 20;
  const auto runs = engine.layout(text, params);
  ASSERT_THAT(runs, SizeIs(1));
  ASSERT_THAT(runs[0].glyphs.size(), Gt(100u));
  for (const auto& glyph : runs[0].glyphs) {
    EXPECT_THAT(glyph.xPosition + glyph.xAdvance, testing::Le(20.001));
  }
  EXPECT_THAT(probe.detectedContextBytesForTesting(), testing::Le(source.size() * 2u));
  EXPECT_THAT(probe.shapedBytesForTesting(),
              testing::AllOf(Gt(source.size()), testing::Le(source.size() * 128u)));
  testing::Test::RecordProperty("context_detection_bytes",
                                std::to_string(probe.detectedContextBytesForTesting()));
  testing::Test::RecordProperty("shaped_range_bytes",
                                std::to_string(probe.shapedBytesForTesting()));
}

struct NativeKanaPositioningCase {
  std::string name;
  std::string sourcePair;
  std::string mappedPair;
  std::string precomposed;
};

class FullWidthKanaNativeTest : public testing::TestWithParam<NativeKanaPositioningCase> {};

TEST_P(FullWidthKanaNativeTest, PositionedMarkPreservesNativeCompositionAndSourceAddressing) {
  DONNER_SKIP_UNLESS_FULL_TEXT_BUILT_IN();
  const auto& input = GetParam();
  Registry registry;
  FontManager fonts(registry);
  const FontHandle font = LoadResvgFont(fonts, "MPLUS1p-Regular.ttf", "Kana Regression");
  ASSERT_THAT(font, Not(Eq(FontHandle())));
  TextBackendFull backend(fonts, registry);
  const auto pair = backend.shapeRun(font, 24, input.mappedPair, 0, input.mappedPair.size(), false,
                                     TextOrientation::Mixed, FontVariant::Normal, false);
  const auto precomposed =
      backend.shapeRun(font, 24, input.precomposed, 0, input.precomposed.size(), false,
                       TextOrientation::Mixed, FontVariant::Normal, false);
  ASSERT_THAT(precomposed.glyphs, SizeIs(1));
  ASSERT_THAT(pair.glyphs, ElementsAre(Field("glyphIndex", &TextBackend::ShapedGlyph::glyphIndex,
                                             AllOf(Gt(0), Eq(precomposed.glyphs[0].glyphIndex)))));
  EXPECT_THAT(pair.glyphs[0].xAdvance, DoubleNear(precomposed.glyphs[0].xAdvance, 1e-5));

  components::ComputedTextComponent text;
  auto span = MakeSpan(input.sourcePair + "A");
  span.textTransform = TextTransform::FullWidth;
  span.xList = {Lengthd(0), std::nullopt, Lengthd(200)};
  text.spans.push_back(std::move(span));
  auto params = MakeTextParams(24);
  params.fontFamilies = {RcString("Kana Regression")};
  params.fontKerning = FontKerning::None;
  TextEngine engine(fonts, registry);
  const auto control = engine.layout(text, params);
  ASSERT_THAT(control, SizeIs(1));
  ASSERT_THAT(control[0].font, Eq(font));
  ASSERT_THAT(control[0].glyphs, SizeIs(2));
  ASSERT_THAT(control[0].glyphs[0].glyphIndex, Eq(pair.glyphs[0].glyphIndex));

  text.spans[0].xList[1] = Lengthd(100);
  const auto positioned = engine.layout(text, params);
  ASSERT_THAT(positioned, SizeIs(1));
  ASSERT_THAT(positioned[0].font, Eq(font));
  ASSERT_THAT(positioned[0].glyphs, ElementsAre(GlyphIndexIs(Eq(control[0].glyphs[0].glyphIndex)),
                                                GlyphIndexIs(Eq(control[0].glyphs[1].glyphIndex))));
  for (size_t i = 0; i < 2; ++i) {
    EXPECT_THAT(positioned[0].glyphs[i].xPosition,
                DoubleNear(control[0].glyphs[i].xPosition, 1e-5));
    EXPECT_THAT(positioned[0].glyphs[i].xAdvance, DoubleNear(control[0].glyphs[i].xAdvance, 1e-5));
    EXPECT_THAT(GlyphFont(positioned[0], positioned[0].glyphs[i]), Eq(font));
  }
  EXPECT_THAT(positioned[0].glyphs, ElementsAre(Field("cluster", &TextGlyph::cluster, 0u),
                                                Field("cluster", &TextGlyph::cluster, 6u)));
  EXPECT_THAT(text.spans[0].text, Eq(RcString(input.sourcePair + "A")));
}

INSTANTIATE_TEST_SUITE_P(
    Positioned, FullWidthKanaNativeTest,
    testing::Values(NativeKanaPositioningCase{"Voiced", "\xef\xbd\xb6\xef\xbe\x9e",
                                              "\xe3\x82\xab\xe3\x82\x99", "\xe3\x82\xac"},
                    NativeKanaPositioningCase{"Semivoiced", "\xef\xbe\x8a\xef\xbe\x9f",
                                              "\xe3\x83\x8f\xe3\x82\x9a", "\xe3\x83\x91"}),
    [](const testing::TestParamInfo<NativeKanaPositioningCase>& info) { return info.param.name; });

// A range shaped in context joins with its neighbors: the middle seen of three takes the same
// medial glyph as when the whole word is shaped at once, not its isolated form.
TEST(TextEngineTest, RangeShapedInContextJoinsWithItsNeighbors) {
  Registry registry;
  FontManager fontManager(registry);
  const FontHandle amiri = LoadResvgFont(fontManager, "Amiri-Regular.ttf", "Amiri");
  ASSERT_TRUE(static_cast<bool>(amiri));
  TextBackendFull backend(fontManager, registry);

  const std::string word = "\xD8\xB3\xD8\xB3\xD8\xB3";  // seen seen seen, at bytes 0, 2 and 4
  const auto whole = backend.shapeRun(amiri, 40.0f, word, 0, word.size(), false,
                                      TextOrientation::Mixed, FontVariant::Normal, false);
  int wholeMiddle = 0;
  for (const auto& glyph : whole.glyphs) {
    if (glyph.cluster == 2) {
      wholeMiddle = glyph.glyphIndex;
    }
  }
  ASSERT_THAT(wholeMiddle, Gt(0));

  const TextBackend::ShapingContext context{0, word.size()};
  const auto middle = backend.shapeRunInContext(amiri, 40.0f, word, context, 2, 2, false,
                                                TextOrientation::Mixed, FontVariant::Normal, true);
  const auto alone = backend.shapeRun(amiri, 40.0f, word, 2, 2, false, TextOrientation::Mixed,
                                      FontVariant::Normal, false);
  ASSERT_THAT(alone.glyphs, SizeIs(1));
  ASSERT_THAT(alone.glyphs[0].glyphIndex, Not(wholeMiddle));  // the isolated form differs
  EXPECT_THAT(middle.glyphs,
              ElementsAre(Field("glyphIndex", &TextBackend::ShapedGlyph::glyphIndex, wholeMiddle)));
}

// A fallback item inside a vertical chunk that contains upright CJK is shaped the way its chunk
// is: vertically, with sideways Latin advanced by its unkerned horizontal advance.
TEST(TextEngineTest, FallbackLatinItemInVerticalChunkUsesTheChunkVerticalShaping) {
  Registry registry;
  FontManager fontManager(registry);
  ASSERT_TRUE(static_cast<bool>(LoadResvgFont(fontManager, "NotoEmoji-Regular.ttf", "Noto Emoji")));
  const FontHandle yellowtail = LoadResvgFont(fontManager, "Yellowtail-Regular.ttf", "Yellowtail");
  ASSERT_TRUE(static_cast<bool>(yellowtail));
  ASSERT_TRUE(static_cast<bool>(LoadResvgFont(fontManager, "MPLUS1p-Regular.ttf", "Mplus 1p")));

  // Noto Emoji has neither; Yellowtail has the Latin but no CJK, so the chunk splits in two items.
  const std::string text =
      "\xE6\x97\xA5\xE6\x9C\xAC"
      "AVATAR";
  const auto runs =
      LayOutFull(registry, fontManager, text,
                 {RcString("Noto Emoji"), RcString("Yellowtail"), RcString("Mplus 1p")},
                 WritingMode::VerticalRl);
  ASSERT_THAT(runs, SizeIs(1));

  TextBackendFull backend(fontManager, registry);
  const auto oracle = backend.shapeRun(yellowtail, runs[0].usedFontSizePx, text, 0, text.size(),
                                       true, TextOrientation::Mixed, FontVariant::Normal, false);
  std::vector<double> expected;
  for (const auto& glyph : oracle.glyphs) {
    if (glyph.cluster >= 6) {
      expected.push_back(glyph.xAdvance);
    }
  }
  std::vector<double> actual;
  for (const TextGlyph& glyph : runs[0].glyphs) {
    if (glyph.cluster >= 6) {
      EXPECT_THAT(glyph.font, testing::Eq(yellowtail));
      actual.push_back(glyph.yAdvance);
    }
  }
  EXPECT_THAT(actual, testing::Pointwise(DoubleNear(1e-9), expected));
}

// A vertical chunk's anchor length runs from the pen position before its first glyph to the pen
// position after its last. Upright CJK glyphs sit below their pen position by the face's vertical
// origin while sideways Latin glyphs sit on it, so a chunk mixing them must not measure from the
// first glyph's drawn position. Middle anchoring shifts every glyph of the start-anchored layout
// back by half the pen extent; with the chunk starting at y=0 and ending on a sideways glyph, that
// extent is the last glyph's end.
TEST(TextEngineTest, VerticalMiddleAnchorCentersPenExtentOfMixedOrientationChunk) {
  for (const bool fullBackend : {false, true}) {
    SCOPED_TRACE(fullBackend ? "full backend" : "simple backend");
    Registry registry;
    FontManager fontManager(registry);
    ASSERT_TRUE(static_cast<bool>(LoadResvgFont(fontManager, "MPLUS1p-Regular.ttf", "Mplus 1p")));
    std::unique_ptr<TextBackend> backend;
    if (fullBackend) {
      backend = std::make_unique<TextBackendFull>(fontManager, registry);
    } else {
      backend = std::make_unique<TextBackendSimple>(fontManager, registry);
    }
    TextEngine engine(fontManager, registry, std::move(backend));

    const auto layOut = [&](TextAnchor anchor) {
      components::ComputedTextComponent text;
      auto span = MakeSpan("\xE6\x97\xA5\xE6\x9C\xAC Ab");  // 日本 Ab
      span.xList.push_back(Lengthd(100.0, Lengthd::Unit::None));
      span.yList.push_back(Lengthd(0.0, Lengthd::Unit::None));
      span.textAnchor = anchor;
      text.spans.push_back(std::move(span));
      TextLayoutParams params = MakeTextParams(20.0);
      params.fontFamilies = {RcString("Mplus 1p")};
      params.writingMode = WritingMode::VerticalRl;
      return engine.layout(text, params);
    };

    const std::vector<TextRun> start = layOut(TextAnchor::Start);
    ASSERT_THAT(start, ElementsAre(RunGlyphsAre(SizeIs(5))));
    // The first glyph is upright and the last sideways at its pen position. The full backend draws
    // the upright glyph below its pen by the face's vertical origin; the simple backend's origin
    // for this face coincides with the pen, so only the full backend exercises the offset.
    ASSERT_THAT(start[0].glyphs.front(), GlyphRotateDegreesIs(DoubleEq(0.0)));
    ASSERT_THAT(start[0].glyphs.back(), GlyphRotateDegreesIs(DoubleEq(90.0)));
    if (fullBackend) {
      ASSERT_THAT(start[0].glyphs.front(), GlyphYPositionIs(Gt(0.0)));
    }
    const double penExtent = start[0].glyphs.back().yPosition + start[0].glyphs.back().yAdvance;

    std::vector<double> expected;
    for (const TextGlyph& glyph : start[0].glyphs) {
      expected.push_back(glyph.yPosition - penExtent / 2.0);
    }
    const std::vector<TextRun> middle = layOut(TextAnchor::Middle);
    ASSERT_THAT(middle, SizeIs(1));
    std::vector<double> actual;
    for (const TextGlyph& glyph : middle[0].glyphs) {
      actual.push_back(glyph.yPosition);
    }
    EXPECT_THAT(actual, testing::Pointwise(DoubleNear(1e-9), expected));
  }
}

// Further vertical anchor cases in the full backend: an end anchor, a chunk that starts sideways
// and ends upright, and an all-upright control whose glyph offsets cancel. Each anchored layout is
// the start-anchored layout shifted back by the anchor's share of the pen extent, which runs from
// y=0 to the last glyph's pen position plus its advance.
TEST(TextEngineTest, VerticalAnchorsMeasurePenExtentForEndSidewaysFirstAndUprightChunks) {
  struct AnchorCase {
    const char* label;
    std::string text;
    TextAnchor anchor;
    double share;
  };
  const AnchorCase cases[] = {
      {"end, upright first", "\xE6\x97\xA5\xE6\x9C\xAC Ab", TextAnchor::End, 1.0},
      {"middle, sideways first", "Ab \xE6\x97\xA5\xE6\x9C\xAC", TextAnchor::Middle, 0.5},
      {"middle, all upright", "\xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E", TextAnchor::Middle, 0.5},
  };
  Registry registry;
  FontManager fontManager(registry);
  ASSERT_TRUE(static_cast<bool>(LoadResvgFont(fontManager, "MPLUS1p-Regular.ttf", "Mplus 1p")));
  TextEngine engine(fontManager, registry,
                    std::make_unique<TextBackendFull>(fontManager, registry));

  for (const AnchorCase& testCase : cases) {
    SCOPED_TRACE(testCase.label);
    const auto layOut = [&](TextAnchor anchor) {
      components::ComputedTextComponent text;
      auto span = MakeSpan(testCase.text);
      span.xList.push_back(Lengthd(100.0, Lengthd::Unit::None));
      span.yList.push_back(Lengthd(0.0, Lengthd::Unit::None));
      span.textAnchor = anchor;
      text.spans.push_back(std::move(span));
      TextLayoutParams params = MakeTextParams(20.0);
      params.fontFamilies = {RcString("Mplus 1p")};
      params.writingMode = WritingMode::VerticalRl;
      return engine.layout(text, params);
    };

    const std::vector<TextRun> start = layOut(TextAnchor::Start);
    ASSERT_THAT(start, SizeIs(1));
    ASSERT_THAT(start[0].glyphs, Not(IsEmpty()));
    const TextGlyph& last = start[0].glyphs.back();
    const double penExtent = last.yPosition - last.verticalOriginOffset + last.yAdvance;

    std::vector<double> expected;
    for (const TextGlyph& glyph : start[0].glyphs) {
      expected.push_back(glyph.yPosition - penExtent * testCase.share);
    }
    const std::vector<TextRun> anchored = layOut(testCase.anchor);
    ASSERT_THAT(anchored, SizeIs(1));
    std::vector<double> actual;
    for (const TextGlyph& glyph : anchored[0].glyphs) {
      actual.push_back(glyph.yPosition);
    }
    EXPECT_THAT(actual, testing::Pointwise(DoubleNear(1e-9), expected));
  }

  // Per-glyph origins can differ, so compare pen positions rather than drawn origins.
  const auto uprightStart = [&] {
    components::ComputedTextComponent text;
    auto span = MakeSpan(cases[2].text);
    span.xList.push_back(Lengthd(100.0, Lengthd::Unit::None));
    span.yList.push_back(Lengthd(0.0, Lengthd::Unit::None));
    text.spans.push_back(std::move(span));
    TextLayoutParams params = MakeTextParams(20.0);
    params.fontFamilies = {RcString("Mplus 1p")};
    params.writingMode = WritingMode::VerticalRl;
    return engine.layout(text, params);
  }();
  ASSERT_THAT(uprightStart, ElementsAre(RunGlyphsAre(SizeIs(3))));
  const auto& upright = uprightStart[0].glyphs;
  EXPECT_THAT(upright.back().yPosition - upright.back().verticalOriginOffset +
                  upright.back().yAdvance -
                  (upright.front().yPosition - upright.front().verticalOriginOffset),
              DoubleNear(60.0, 1e-9));
}

// Vertical spacingAndGlyphs stretches upright glyphs along the inline axis, so the distance from
// each glyph's pen position to its drawn origin stretches with it. With the chunk starting at
// y=0, every inline coordinate of the stretched layout is the natural one times the factor.
TEST(TextEngineTest, VerticalSpacingAndGlyphsScalesUprightGlyphsFromTheirPenPositions) {
  Registry registry;
  FontManager fontManager(registry);
  ASSERT_TRUE(static_cast<bool>(LoadResvgFont(fontManager, "MPLUS1p-Regular.ttf", "Mplus 1p")));
  TextEngine engine(fontManager, registry,
                    std::make_unique<TextBackendFull>(fontManager, registry));

  constexpr double kScale = 2.0;
  const auto layOut = [&](std::optional<double> spanLength, std::optional<double> elementLength) {
    components::ComputedTextComponent text;
    auto span = MakeSpan("\xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E");  // three upright CJK glyphs
    span.xList.push_back(Lengthd(100.0, Lengthd::Unit::None));
    span.yList.push_back(Lengthd(0.0, Lengthd::Unit::None));
    if (spanLength) {
      span.textLength = Lengthd(*spanLength, Lengthd::Unit::None);
      span.lengthAdjust = LengthAdjust::SpacingAndGlyphs;
    }
    text.spans.push_back(std::move(span));
    TextLayoutParams params = MakeTextParams(20.0);
    params.fontFamilies = {RcString("Mplus 1p")};
    params.writingMode = WritingMode::VerticalRl;
    if (elementLength) {
      params.textLength = Lengthd(*elementLength, Lengthd::Unit::None);
      params.lengthAdjust = LengthAdjust::SpacingAndGlyphs;
    }
    return engine.layout(text, params);
  };

  const std::vector<TextRun> natural = layOut(std::nullopt, std::nullopt);
  ASSERT_THAT(natural, ElementsAre(RunGlyphsAre(SizeIs(3))));
  // The upright glyphs sit below their pen positions, so a scale about the first drawn origin
  // would differ from a scale about the pen.
  ASSERT_THAT(natural[0].glyphs.front(), GlyphYPositionIs(Gt(0.0)));
  const auto& first = natural[0].glyphs.front();
  const auto& last = natural[0].glyphs.back();
  const double naturalLength = last.yPosition - last.verticalOriginOffset + last.yAdvance -
                               (first.yPosition - first.verticalOriginOffset);
  std::vector<double> expected;
  for (const TextGlyph& glyph : natural[0].glyphs) {
    expected.push_back(glyph.yPosition * kScale);
  }

  for (const bool onSpan : {true, false}) {
    SCOPED_TRACE(onSpan ? "span textLength" : "element textLength");
    const std::optional<double> length = naturalLength * kScale;
    const std::vector<TextRun> stretched =
        onSpan ? layOut(length, std::nullopt) : layOut(std::nullopt, length);
    ASSERT_THAT(stretched, ElementsAre(RunGlyphsAre(SizeIs(3))));
    std::vector<double> actual;
    for (const TextGlyph& glyph : stretched[0].glyphs) {
      actual.push_back(glyph.yPosition);
    }
    EXPECT_THAT(actual, testing::Pointwise(DoubleNear(1e-6), expected));
    EXPECT_THAT(stretched[0].glyphs,
                Each(GlyphStretchScaleYIs(FloatEq(static_cast<float>(kScale)))));
  }
}

TEST(TextEngineTest, ScriptedRtlChunkYOverrideKeepsVisualGlyphsOnSameBaseline) {
  Registry registry;
  FontManager fontManager(registry);
  TextEngine engine = MakeScriptedEngine(registry, fontManager, /*reverseClusters=*/true);

  components::ComputedTextComponent text;
  auto span = MakeSpan("ABCD");
  span.xList = {Lengthd(0.0, Lengthd::Unit::None), std::nullopt,
                Lengthd(50.0, Lengthd::Unit::None)};
  span.yList = {Lengthd(0.0, Lengthd::Unit::None), std::nullopt,
                Lengthd(60.0, Lengthd::Unit::None)};
  text.spans.push_back(std::move(span));

  const auto runs = engine.layout(text, MakeTextParams(20.0));

  EXPECT_THAT(runs, ElementsAre(RunGlyphsAre(ElementsAre(_, _, GlyphYPositionIs(DoubleEq(60.0)),
                                                         GlyphYPositionIs(DoubleEq(60.0))))));
}

TEST(TextEngineTest, UsesCoverageFallbackForArabicText) {
  Registry registry;
  FontManager fontManager(registry);
  TextEngine engine(fontManager, registry);

  const FontHandle notoSans = LoadResvgFont(fontManager, "NotoSans-Regular.ttf", "Noto Sans");
  ASSERT_TRUE(static_cast<bool>(notoSans));
  const FontHandle amiri = LoadResvgFont(fontManager, "Amiri-Regular.ttf", "Amiri");
  ASSERT_TRUE(static_cast<bool>(amiri));

  components::ComputedTextComponent text;
  auto span = MakeSpan("\xD9\x87\xD8\xA7\xD9\x84\xD9\x88");  // هالو
  span.xList.push_back(Lengthd(100.0, Lengthd::Unit::None));
  span.yList.push_back(Lengthd(110.0, Lengthd::Unit::None));
  span.rotateList = {45.0};
  text.spans.push_back(std::move(span));

  TextLayoutParams params = MakeTextParams(64.0);
  params.fontFamilies = {RcString("Noto Sans")};
  const auto runs = engine.layout(text, params);

  // The run keeps the span's face; each Arabic glyph falls back to the face that covers it.
  EXPECT_THAT(runs, ElementsAre(AllOf(
                        RunFontIs(notoSans),
                        RunGlyphsAre(AllOf(Not(IsEmpty()),
                                           Each(AllOf(GlyphIndexIs(Gt(0)),
                                                      Field("font", &TextGlyph::font, amiri))))))));
}

TEST(TextEngineTest, UsesCoverageFallbackForVerticalJapaneseText) {
  if (!IsFullTextBuiltIn()) {
    GTEST_SKIP() << "Vertical CJK offset assertions require the full text backend.";
  }

  Registry registry;
  FontManager fontManager(registry);
  TextEngine engine(fontManager, registry);

  const FontHandle japaneseFont = LoadResvgFont(fontManager, "MPLUS1p-Regular.ttf", "MPLUS 1p");
  ASSERT_TRUE(static_cast<bool>(japaneseFont));
  EXPECT_TRUE(static_cast<bool>(fontManager.findFont("Mplus 1p")));

  components::ComputedTextComponent text;
  auto span = MakeSpan("\xE6\x97\xA5\xE6\x9C\xAC");  // 日本
  span.xList.push_back(Lengthd(100.0, Lengthd::Unit::None));
  span.yList.push_back(Lengthd(30.0, Lengthd::Unit::None));
  text.spans.push_back(std::move(span));

  TextLayoutParams params = MakeTextParams(64.0);
  params.fontFamilies = {RcString("Mplus 1p")};
  params.writingMode = WritingMode::VerticalRl;
  const auto runs = engine.layout(text, params);

  ASSERT_THAT(runs, ElementsAre(RunGlyphsAre(AllOf(SizeIs(2), Each(GlyphIndexIs(Gt(0)))))));

  const float scale = engine.scaleForEmToPixels(runs[0].font, 64.0f);
  const Path firstGlyphPath =
      engine.glyphOutline(runs[0].font, runs[0].glyphs[0].glyphIndex, scale);
  ASSERT_THAT(firstGlyphPath.commands(), Not(IsEmpty()));

  Box2d positionedBounds = firstGlyphPath.bounds();
  positionedBounds += Vector2d(runs[0].glyphs[0].xPosition, runs[0].glyphs[0].yPosition);
  const double centerX = (positionedBounds.topLeft.x + positionedBounds.bottomRight.x) * 0.5;
  EXPECT_NEAR(centerX, 100.0, 2.0);
  EXPECT_GT(positionedBounds.topLeft.y, 34.0);
  EXPECT_LT(positionedBounds.topLeft.y, 42.0);
}

TEST(TextEngineTest, SupplementaryCodepointPositionsPreserveEmojiClusterShaping) {
  if (!IsFullTextBuiltIn()) {
    GTEST_SKIP() << "Bitmap emoji shaping requires the full text backend.";
  }

  Registry registry;
  FontManager fontManager(registry);
  TextEngine engine(fontManager, registry);

  ASSERT_TRUE(
      static_cast<bool>(LoadResvgFont(fontManager, "NotoColorEmoji.ttf", "Noto Color Emoji")));

  components::ComputedTextComponent text;
  auto span = MakeSpan(
      "\xF0\x9F\x98\x81\xF0\x9F\xA6\x80\xF0\x9F\x8F\xB3\xEF\xB8\x8F\xE2\x80\x8D"
      "\xF0\x9F\x8C\x88");
  span.xList.push_back(Lengthd(52.0, Lengthd::Unit::None));
  span.yList = {Lengthd(90.0, Lengthd::Unit::None), Lengthd(111.0, Lengthd::Unit::None),
                Lengthd(130.0, Lengthd::Unit::None)};
  text.spans.push_back(std::move(span));

  TextLayoutParams params = MakeTextParams(32.0);
  params.fontFamilies = {RcString("Noto Color Emoji")};
  const auto runs = engine.layout(text, params);

  EXPECT_THAT(runs,
              ElementsAre(RunGlyphsAre(ElementsAre(GlyphYPositionIs(DoubleNear(90.0, 1.0)),
                                                   GlyphYPositionIs(DoubleNear(111.0, 1.0)),
                                                   GlyphYPositionIs(DoubleNear(130.0, 1.0))))));
}

TEST(TextEngineTest, JoinedShapingKeepsPositioningSlotsAndRelativeCarry) {
  DONNER_SKIP_UNLESS_FULL_TEXT_BUILT_IN();
  struct Case {
    const char* file;
    const char* family;
    const char* prefix;
    const char* following;
    bool bitmapOnly;
  };
  const Case cases[] = {
      {"NotoSansDevanagari-Regular.ttf", "Noto Sans Devanagari",
       "\xE0\xA4\x95\xE2\x80\x8D\xE0\xA4\xBF", "B", false},
      {"NotoColorEmoji.ttf", "Noto Color Emoji", "\xF0\x9F\x91\xA9\xE2\x80\x8D\xF0\x9F\x92\xBB",
       "\xF0\x9F\x98\x80", true},
  };
  for (const auto& test : cases) {
    SCOPED_TRACE(test.family);
    Registry registry;
    FontManager manager(registry);
    const FontHandle font = LoadResvgFont(manager, test.file, test.family);
    ASSERT_TRUE(static_cast<bool>(font));
    TextEngine engine(manager, registry);
    TextBackendFull backend(manager, registry);
    const std::string prefix(test.prefix);
    const auto shaped =
        backend.shapeRun(font, 20, prefix, 0, prefix.size(), false, FontVariant::Normal, false);
    ASSERT_FALSE(shaped.glyphs.empty());
    for (const auto& glyph : shaped.glyphs) {
      EXPECT_EQ(glyph.cluster, 0u);
    }
    components::ComputedTextComponent text;
    auto first = MakeSpan(prefix);
    first.xList = {Lengthd(15), Lengthd(99), Lengthd(99)};
    first.yList = {Lengthd(80), Lengthd(99), Lengthd(99)};
    first.dxList = {Lengthd(1), Lengthd(2), Lengthd(3)};
    first.dyList = {Lengthd(1), Lengthd(2), Lengthd(3)};
    first.rotateList = {0, 10, 20, 30};
    text.spans.push_back(std::move(first));
    auto following = MakeSpan(test.following);
    following.xList = {Lengthd(85)};
    following.yList = {Lengthd(130)};
    following.dxList = {Lengthd(4)};
    following.dyList = {Lengthd(4)};
    following.rotateList = {30};
    text.spans.push_back(std::move(following));
    auto params = MakeTextParams(20);
    params.fontFamilies = {RcString(test.family)};
    const auto runs = engine.layout(text, params);
    ASSERT_EQ(runs.size(), 2u);
    ASSERT_EQ(runs[0].glyphs.size(), shaped.glyphs.size());
    ASSERT_EQ(runs[1].glyphs.size(), 1u);
    EXPECT_THAT(runs[0].glyphs.front(),
                AllOf(GlyphXPositionIs(DoubleEq(16)), GlyphYPositionIs(DoubleEq(81)),
                      GlyphRotateDegreesIs(DoubleEq(0))));
    EXPECT_THAT(runs[1].glyphs.front(),
                AllOf(GlyphXPositionIs(DoubleEq(94)), GlyphYPositionIs(DoubleEq(139)),
                      GlyphRotateDegreesIs(DoubleEq(30))));
    double shapedAdvance = 0;
    for (size_t index = 0; index < shaped.glyphs.size(); ++index) {
      EXPECT_THAT(
          runs[0].glyphs[index],
          AllOf(GlyphXPositionIs(DoubleEq(16 + shapedAdvance + shaped.glyphs[index].xOffset)),
                GlyphYPositionIs(DoubleEq(81 + shaped.glyphs[index].yOffset)),
                GlyphRotateDegreesIs(DoubleEq(0))));
      shapedAdvance += shaped.glyphs[index].xAdvance;
    }
    size_t visibleGlyphs = 0;
    size_t invisibleGlyphs = 0;
    for (const auto& run : runs) {
      EXPECT_EQ(run.font, font);
      EXPECT_EQ(engine.isBitmapOnly(run.font), test.bitmapOnly);
      const float scale = engine.scaleForEmToPixels(run.font, run.usedFontSizePx);
      for (const auto& glyph : run.glyphs) {
        EXPECT_EQ(glyph.cluster, 0u);
        const Path outline = engine.glyphOutline(run.font, glyph.glyphIndex, scale);
        const auto bitmap = engine.bitmapGlyph(run.font, glyph.glyphIndex, scale);
        if (test.bitmapOnly) {
          EXPECT_TRUE(outline.empty());
          ASSERT_TRUE(bitmap.has_value());
          EXPECT_GT(bitmap->width, 0);
          EXPECT_GT(bitmap->height, 0);
          EXPECT_EQ(bitmap->rgbaPixels.size(),
                    static_cast<size_t>(bitmap->width) * bitmap->height * 4u);
          bool hasInk = false;
          for (size_t alpha = 3; alpha < bitmap->rgbaPixels.size(); alpha += 4) {
            hasInk |= bitmap->rgbaPixels[alpha] != 0;
          }
          EXPECT_TRUE(hasInk);
          ++visibleGlyphs;
        } else if (!outline.empty()) {
          ++visibleGlyphs;
        } else {
          EXPECT_EQ(glyph.xAdvance, 0);
          ++invisibleGlyphs;
        }
      }
    }
    EXPECT_GE(visibleGlyphs, test.bitmapOnly ? 2u : 3u);
    if (!test.bitmapOnly) {
      EXPECT_EQ(invisibleGlyphs, 1u);
    }
  }
}

TEST(TextEngineTest, CombiningMarkAfterSpaceAppliesWordSpacingOnce) {
  for (bool fullBackend : {false, true}) {
    SCOPED_TRACE(fullBackend ? "full backend" : "simple backend");
    Registry registry;
    FontManager fontManager(registry);
    const FontHandle font = LoadResvgFont(fontManager, "NotoSans-Regular.ttf", "Noto Sans");
    ASSERT_THAT(static_cast<bool>(font), testing::IsTrue());
    std::unique_ptr<TextBackend> backend;
    if (fullBackend) {
      backend = std::make_unique<TextBackendFull>(fontManager, registry);
    } else {
      backend = std::make_unique<TextBackendSimple>(fontManager, registry);
    }
    const std::string value =
        "A \xCC\x81"
        "B";
    const auto shaped =
        backend->shapeRun(font, 24.0f, value, 0, value.size(), false, FontVariant::Normal, false);
    ASSERT_THAT(shaped.glyphs, SizeIs(4));
    ASSERT_THAT(shaped.glyphs[2].xAdvance, DoubleEq(0.0));
    TextEngine engine(fontManager, registry, std::move(backend));

    components::ComputedTextComponent text;
    text.spans.push_back(MakeSpan(value));
    TextLayoutParams params = MakeTextParams(24.0);
    params.fontFamilies = {RcString("Noto Sans")};
    const auto ordinary = engine.layout(text, params);
    ASSERT_THAT(ordinary, ElementsAre(RunGlyphsAre(SizeIs(4))));

    text.spans[0].wordSpacingPx = 11.0;
    const auto spaced = engine.layout(text, params);
    ASSERT_THAT(spaced, ElementsAre(RunGlyphsAre(SizeIs(4))));
    EXPECT_THAT(spaced[0].glyphs[2],
                GlyphXPositionIs(DoubleNear(ordinary[0].glyphs[2].xPosition, 1e-6)));
    EXPECT_THAT(spaced[0].glyphs.back(),
                GlyphXPositionIs(DoubleNear(ordinary[0].glyphs.back().xPosition + 11.0, 1e-6)));
    EXPECT_THAT(spaced[0].glyphs[2],
                Field("cluster", &TextGlyph::cluster, shaped.glyphs[2].cluster));
  }
}

TEST(TextEngineTest, RotatesCombiningMarkOffsetsWithBaseGlyph) {
  Registry registry;
  FontManager fontManager(registry);
  TextEngine engine(fontManager, registry);

  ASSERT_TRUE(static_cast<bool>(LoadResvgFont(fontManager, "NotoSans-Regular.ttf", "Noto Sans")));

  components::ComputedTextComponent text;
  auto span = MakeSpan("o\xCC\xB2");
  span.xList.push_back(Lengthd(100.0, Lengthd::Unit::None));
  span.yList.push_back(Lengthd(100.0, Lengthd::Unit::None));
  text.spans.push_back(span);

  TextLayoutParams params = MakeTextParams(64.0);
  params.fontFamilies = {RcString("Noto Sans")};

  const auto unrotatedRuns = engine.layout(text, params);
  ASSERT_THAT(unrotatedRuns, ElementsAre(RunGlyphsAre(SizeIs(2))));

  text.spans[0].rotateList = {30.0};
  const auto rotatedRuns = engine.layout(text, params);
  ASSERT_THAT(rotatedRuns, ElementsAre(RunGlyphsAre(SizeIs(2))));

  const auto& unrotatedBase = unrotatedRuns[0].glyphs[0];
  const auto& unrotatedMark = unrotatedRuns[0].glyphs[1];
  const auto& rotatedBase = rotatedRuns[0].glyphs[0];
  const auto& rotatedMark = rotatedRuns[0].glyphs[1];

  const double dx = unrotatedMark.xPosition - unrotatedBase.xPosition;
  const double dy = unrotatedMark.yPosition - unrotatedBase.yPosition;
  const double angle = 30.0 * MathConstants<double>::kDegToRad;
  const double expectedDx = dx * std::cos(angle) - dy * std::sin(angle);
  const double expectedDy = dx * std::sin(angle) + dy * std::cos(angle);

  EXPECT_THAT(rotatedRuns[0].glyphs, ElementsAre(GlyphRotateDegreesIs(DoubleEq(30.0)),
                                                 GlyphRotateDegreesIs(DoubleEq(30.0))));
  EXPECT_NEAR(rotatedMark.xPosition - rotatedBase.xPosition, expectedDx, 1.0);
  EXPECT_NEAR(rotatedMark.yPosition - rotatedBase.yPosition, expectedDy, 1.0);
}

TEST(TextEngineTest, VerticalSidewaysCombiningMarkMatchesRotatedHorizontalGeometry) {
  if (!IsFullTextBuiltIn()) {
    GTEST_SKIP() << "Combining-mark positioning requires the full text backend.";
  }

  Registry registry;
  FontManager fontManager(registry);
  TextEngine engine(fontManager, registry);

  ASSERT_TRUE(static_cast<bool>(LoadResvgFont(fontManager, "NotoSans-Regular.ttf", "Noto Sans")));

  components::ComputedTextComponent text;
  auto span = MakeSpan("x\xCC\x81");
  span.xList.push_back(Lengthd(100.0, Lengthd::Unit::None));
  span.yList.push_back(Lengthd(100.0, Lengthd::Unit::None));
  text.spans.push_back(std::move(span));

  TextLayoutParams horizontalParams = MakeTextParams(64.0);
  horizontalParams.fontFamilies = {RcString("Noto Sans")};
  const auto horizontalRuns = engine.layout(text, horizontalParams);
  ASSERT_THAT(horizontalRuns, ElementsAre(RunGlyphsAre(SizeIs(2))));

  TextLayoutParams verticalParams = horizontalParams;
  verticalParams.writingMode = WritingMode::VerticalRl;
  const auto verticalRuns = engine.layout(text, verticalParams);
  ASSERT_THAT(verticalRuns, ElementsAre(RunGlyphsAre(SizeIs(2))));

  const Vector2d horizontalDelta(
      horizontalRuns[0].glyphs[1].xPosition - horizontalRuns[0].glyphs[0].xPosition,
      horizontalRuns[0].glyphs[1].yPosition - horizontalRuns[0].glyphs[0].yPosition);
  const Vector2d verticalDelta(
      verticalRuns[0].glyphs[1].xPosition - verticalRuns[0].glyphs[0].xPosition,
      verticalRuns[0].glyphs[1].yPosition - verticalRuns[0].glyphs[0].yPosition);

  EXPECT_THAT(verticalDelta.x, DoubleNear(-horizontalDelta.y, 0.01));
  EXPECT_THAT(verticalDelta.y, DoubleNear(horizontalDelta.x, 0.01));
}

TEST(TextEngineTest, UprightLatinUsesVerticalShapingWithoutAdvancingCombiningMarks) {
  if (!IsFullTextBuiltIn()) {
    GTEST_SKIP() << "Vertical HarfBuzz shaping requires the full text backend.";
  }

  Registry registry;
  FontManager fontManager(registry);
  const FontHandle font = LoadResvgFont(fontManager, "NotoSans-Regular.ttf", "Noto Sans");
  ASSERT_THAT(static_cast<bool>(font), testing::IsTrue());
  TextBackendFull backend(fontManager, registry);
  const std::string value =
      "x\xCC\x81"
      "B";

  const auto upright = backend.shapeRun(font, 32.0f, value, 0, value.size(), true,
                                        TextOrientation::Upright, FontVariant::Normal, false);
  ASSERT_THAT(upright.glyphs, SizeIs(3));
  EXPECT_THAT(upright.glyphs[0].xAdvance, DoubleEq(0.0));
  EXPECT_THAT(upright.glyphs[0].yAdvance, Gt(0.0));
  EXPECT_THAT(upright.glyphs[1].xAdvance, DoubleEq(0.0));
  EXPECT_THAT(upright.glyphs[1].yAdvance, DoubleEq(0.0));
  EXPECT_THAT(upright.glyphs[2].xAdvance, DoubleEq(0.0));
  EXPECT_THAT(upright.glyphs[2].yAdvance, Gt(0.0));

  components::ComputedTextComponent text;
  auto span = MakeSpan(value);
  span.textOrientation = TextOrientation::Upright;
  text.spans.push_back(std::move(span));
  TextLayoutParams params = MakeTextParams(32.0);
  params.fontFamilies = {RcString("Noto Sans")};
  params.writingMode = WritingMode::VerticalRl;
  TextEngine engine(fontManager, registry,
                    std::make_unique<TextBackendFull>(fontManager, registry));
  const auto runs = engine.layout(text, params);
  ASSERT_THAT(runs, ElementsAre(RunGlyphsAre(SizeIs(3))));
  const Vector2d expectedMarkFromBase(
      upright.glyphs[1].xOffset - upright.glyphs[0].xOffset,
      upright.glyphs[0].yAdvance + upright.glyphs[1].yOffset - upright.glyphs[0].yOffset);
  EXPECT_THAT(runs[0].glyphs[1].xPosition - runs[0].glyphs[0].xPosition,
              DoubleNear(expectedMarkFromBase.x, 1e-6));
  EXPECT_THAT(runs[0].glyphs[1].yPosition - runs[0].glyphs[0].yPosition,
              DoubleNear(expectedMarkFromBase.y, 1e-6));
  EXPECT_THAT(runs[0].glyphs[1].yAdvance, DoubleEq(0.0));
  const double basePenY = runs[0].glyphs[0].yPosition - upright.glyphs[0].yOffset;
  const double nextPenY = runs[0].glyphs[2].yPosition - upright.glyphs[2].yOffset;
  EXPECT_THAT(nextPenY, DoubleNear(basePenY + upright.glyphs[0].yAdvance, 1e-6));

  const float outlineScale = engine.scaleForEmToPixels(runs[0].font, 32.0f);
  Box2d baseBounds =
      engine.glyphOutline(runs[0].font, runs[0].glyphs[0].glyphIndex, outlineScale).bounds();
  Box2d markBounds =
      engine.glyphOutline(runs[0].font, runs[0].glyphs[1].glyphIndex, outlineScale).bounds();
  baseBounds += Vector2d(runs[0].glyphs[0].xPosition, runs[0].glyphs[0].yPosition);
  markBounds += Vector2d(runs[0].glyphs[1].xPosition, runs[0].glyphs[1].yPosition);
  EXPECT_THAT(markBounds.bottomRight.y, Lt(baseBounds.bottomRight.y));
  EXPECT_THAT(markBounds.bottomRight.x, Gt(baseBounds.topLeft.x));
  EXPECT_THAT(markBounds.topLeft.x, Lt(baseBounds.bottomRight.x));
}

TEST(TextEngineTest, SimpleUprightCombiningMarkStaysOnBaseCell) {
  Registry registry;
  FontManager fontManager(registry);
  const FontHandle font = LoadResvgFont(fontManager, "NotoSans-Regular.ttf", "Noto Sans");
  ASSERT_THAT(static_cast<bool>(font), testing::IsTrue());
  TextBackendSimple backend(fontManager, registry);
  const std::string value =
      "x\xCC\x81"
      "B";
  const auto shaped = backend.shapeRun(font, 32.0f, value, 0, value.size(), true,
                                       TextOrientation::Upright, FontVariant::Normal, false);
  ASSERT_THAT(shaped.glyphs, SizeIs(3));
  ASSERT_THAT(shaped.glyphs[1].yAdvance, DoubleEq(0.0));

  components::ComputedTextComponent text;
  auto span = MakeSpan(value);
  span.textOrientation = TextOrientation::Upright;
  text.spans.push_back(std::move(span));
  TextLayoutParams params = MakeTextParams(32.0);
  params.fontFamilies = {RcString("Noto Sans")};
  params.writingMode = WritingMode::VerticalRl;
  TextEngine engine(fontManager, registry,
                    std::make_unique<TextBackendSimple>(fontManager, registry));
  const auto runs = engine.layout(text, params);
  ASSERT_THAT(runs, ElementsAre(RunGlyphsAre(SizeIs(3))));
  EXPECT_THAT(runs[0].glyphs[1].yAdvance, DoubleEq(0.0));
  EXPECT_THAT(runs[0].glyphs[1].yPosition, DoubleNear(runs[0].glyphs[0].yPosition, 1e-6));
  const double basePenY = runs[0].glyphs[0].yPosition - shaped.glyphs[0].yOffset;
  const double nextPenY = runs[0].glyphs[2].yPosition - shaped.glyphs[2].yOffset;
  EXPECT_THAT(nextPenY, DoubleNear(basePenY + shaped.glyphs[0].yAdvance, 1e-6));
}

TEST(TextEngineTest, SidewaysCjkUsesHorizontalShapingMetrics) {
  if (!IsFullTextBuiltIn()) {
    GTEST_SKIP() << "HarfBuzz shaping requires the full text backend.";
  }

  Registry registry;
  FontManager fontManager(registry);
  const FontHandle font = LoadResvgFont(fontManager, "MPLUS1p-Regular.ttf", "MPLUS 1p");
  ASSERT_THAT(static_cast<bool>(font), testing::IsTrue());
  TextBackendFull backend(fontManager, registry);
  const std::string value = "\xE6\x97\xA5\xE6\x9C\xAC";

  const auto sideways = backend.shapeRun(font, 32.0f, value, 0, value.size(), true,
                                         TextOrientation::Sideways, FontVariant::Normal, false);
  ASSERT_THAT(sideways.glyphs, SizeIs(2));
  for (const auto& glyph : sideways.glyphs) {
    EXPECT_THAT(glyph.xAdvance, Gt(0.0));
    EXPECT_THAT(glyph.yAdvance, DoubleEq(0.0));
  }
}

TEST(TextEngineTest, VerticalCrossSpanKerningMatchesUnsplitOrientation) {
  if (!IsFullTextBuiltIn()) {
    GTEST_SKIP() << "HarfBuzz shaping requires the full text backend.";
  }

  for (const TextOrientation orientation : {TextOrientation::Upright, TextOrientation::Sideways}) {
    SCOPED_TRACE(testing::PrintToString(orientation));
    Registry registry;
    FontManager fontManager(registry);
    ASSERT_TRUE(static_cast<bool>(LoadResvgFont(fontManager, "NotoSans-Regular.ttf", "Noto Sans")));
    TextEngine engine(fontManager, registry);

    auto layout = [&](bool split) {
      components::ComputedTextComponent text;
      auto first = MakeSpan(split ? "A" : "AV");
      first.textOrientation = orientation;
      text.spans.push_back(std::move(first));
      if (split) {
        auto second = MakeSpan("V");
        second.startsNewChunk = false;
        second.textOrientation = orientation;
        text.spans.push_back(std::move(second));
      }
      TextLayoutParams params = MakeTextParams(64.0);
      params.fontFamilies = {RcString("Noto Sans")};
      params.writingMode = WritingMode::VerticalRl;
      return engine.layout(text, params);
    };

    const auto unsplit = layout(false);
    const auto split = layout(true);
    ASSERT_THAT(unsplit, ElementsAre(RunGlyphsAre(SizeIs(2))));
    ASSERT_THAT(split, ElementsAre(RunGlyphsAre(SizeIs(1)), RunGlyphsAre(SizeIs(1))));
    EXPECT_THAT(split[1].glyphs[0].yPosition, DoubleNear(unsplit[0].glyphs[1].yPosition, 1e-6));
  }
}

TEST(TextEngineTest, TextPathSpacingPreservesFullShapingCombiningMarkCluster) {
  Registry registry;
  FontManager fontManager(registry);
  const FontHandle font = LoadResvgFont(fontManager, "NotoSans-Regular.ttf", "Noto Sans");
  ASSERT_THAT(static_cast<bool>(font), testing::IsTrue()) << "Noto Sans fixture font must load";
  TextBackendFull backend(fontManager, registry);
  const std::string value =
      "q\xCC\x81"
      "B";
  const auto shaped =
      backend.shapeRun(font, 24.0f, value, 0, value.size(), false, FontVariant::Normal, false);
  ASSERT_THAT(shaped.glyphs, ElementsAre(Field("cluster", &TextBackend::ShapedGlyph::cluster, 0u),
                                         Field("cluster", &TextBackend::ShapedGlyph::cluster, 0u),
                                         Field("cluster", &TextBackend::ShapedGlyph::cluster, 3u)));
  ASSERT_THAT(shaped.glyphs[1].xAdvance, DoubleEq(0.0));
  ASSERT_THAT(shaped.glyphs[1].glyphIndex, Not(0));
  const double clusterAdvance = shaped.glyphs[0].xAdvance + shaped.glyphs[1].xAdvance;
  const double target = clusterAdvance + shaped.glyphs[2].xAdvance + 40.0;
  components::ComputedTextComponent text;
  auto span = MakeSpan(value);
  span.pathSpline = PathBuilder().moveTo(Vector2d(0.0, 0.0)).lineTo(Vector2d(500.0, 0.0)).build();
  span.textLength = Lengthd(target, Lengthd::Unit::None);
  span.lengthAdjust = LengthAdjust::Spacing;
  text.spans.push_back(std::move(span));
  TextLayoutParams params = MakeTextParams(24.0);
  params.fontFamilies = {RcString("Noto Sans")};
  TextEngine engine(fontManager, registry,
                    std::make_unique<TextBackendFull>(fontManager, registry));
  const auto runs = engine.layout(text, params);
  EXPECT_THAT(
      runs,
      ElementsAre(RunGlyphsAre(ElementsAre(
          AllOf(GlyphXPositionIs(DoubleNear(shaped.glyphs[0].xOffset, 1e-6)),
                GlyphYPositionIs(DoubleNear(shaped.glyphs[0].yOffset, 1e-6))),
          AllOf(GlyphXPositionIs(
                    DoubleNear(shaped.glyphs[0].xAdvance + shaped.glyphs[1].xOffset, 1e-6)),
                GlyphYPositionIs(DoubleNear(shaped.glyphs[1].yOffset, 1e-6))),
          GlyphXPositionIs(DoubleNear(clusterAdvance + shaped.glyphs[2].xOffset + 40.0, 1e-6))))));
}

TEST(TextEngineTest, TextPathStretchFollowsEachGlyphChord) {
  Registry registry;
  FontManager fontManager(registry);
  const Path path = PathBuilder()
                        .moveTo(Vector2d(0.0, 0.0))
                        .curveTo(Vector2d(0.0, 100.0), Vector2d(100.0, 100.0), Vector2d(100.0, 0.0))
                        .build();
  components::ComputedTextComponent text;
  auto span = MakeSpan("AB");
  span.pathSpline = path;
  span.textPathMethod = components::TextPathMethod::Stretch;
  text.spans.push_back(std::move(span));

  TextEngine engine(fontManager, registry);
  const auto runs = engine.layout(text, MakeTextParams(24.0));

  ASSERT_THAT(runs, SizeIs(1));
  ASSERT_THAT(runs[0].glyphs, SizeIs(2));
  ASSERT_TRUE(runs[0].stretchedTextPath);
  double expectedOrigin = 0.0;
  for (const TextGlyph& glyph : runs[0].glyphs) {
    ASSERT_TRUE(glyph.textPathOrigin);
    EXPECT_NEAR(*glyph.textPathOrigin, expectedOrigin, 1e-6);
    expectedOrigin += glyph.xAdvance;
  }
}

TEST(TextEngineTest, TextPathMeasurementRetentionUsesDocumentFamilyBudget) {
  Registry registry;
  components::DocumentResourceFamilyBudget::Limits limits;
  limits.geometryBytes = 16 * 1024 * 1024;
  limits.maximumTotalRetainedBytes = 16 * 1024 * 1024;
  auto family = std::make_shared<components::DocumentResourceFamilyBudget>(limits);
  registry.ctx().emplace<components::DocumentResourceFamilyContext>(family);
  FontManager fontManager(registry);
  TextEngine engine(fontManager, registry);
  const Path path = PathBuilder()
                        .moveTo(Vector2d(0.0, 0.0))
                        .curveTo(Vector2d(0.0, 1e7), Vector2d(1e7, 1e7), Vector2d(1e7, 0.0))
                        .build();
  std::vector<std::vector<TextRun>> retainedRuns;
  retainedRuns.reserve(32);
  std::size_t admitted = 0;
  for (int root = 0; root < 32; ++root) {
    components::ComputedTextComponent text;
    auto span = MakeSpan("A");
    span.pathSpline = path;
    span.textPathSourceEntity = registry.create();
    span.textPathMethod = components::TextPathMethod::Stretch;
    text.spans.push_back(std::move(span));
    auto runs = engine.layout(text, MakeTextParams(24.0));
    if (!runs.empty() && runs.front().stretchedTextPath) {
      ++admitted;
    }
    retainedRuns.push_back(std::move(runs));
  }

  EXPECT_THAT(admitted, AllOf(Gt(0u), Lt(32u)));
  EXPECT_LE(family->retainedBytes(components::DocumentResourceFamilyBudget::Kind::Geometry),
            limits.geometryBytes);
  EXPECT_FALSE(family->securityStats().rejected);
}

TEST(TextEngineTest, TextPathMeasurementWorkIsCumulativeAfterReleasedAlignPaths) {
  Registry registry;
  components::DocumentResourceFamilyBudget::Limits limits;
  limits.textPathMeasurementWorkUnits = 4;
  auto family = std::make_shared<components::DocumentResourceFamilyBudget>(limits);
  registry.ctx().emplace<components::DocumentResourceFamilyContext>(family);
  FontManager fontManager(registry);
  TextEngine engine(fontManager, registry);
  const Path path = PathBuilder().moveTo(Vector2d(0.0, 0.0)).lineTo(Vector2d(100.0, 0.0)).build();
  std::size_t admitted = 0;
  for (int root = 0; root < 5; ++root) {
    components::ComputedTextComponent text;
    auto span = MakeSpan("A");
    span.pathSpline = path;
    span.textPathSourceEntity = registry.create();
    text.spans.push_back(std::move(span));
    const auto runs = engine.layout(text, MakeTextParams(24.0));
    if (!runs.empty() && !runs.front().glyphs.empty()) {
      ++admitted;
    }
  }

  EXPECT_EQ(admitted, 2u);
  EXPECT_EQ(family->securityStats().textPathMeasurementWorkUnits, 4u);
  EXPECT_EQ(family->retainedBytes(components::DocumentResourceFamilyBudget::Kind::Geometry), 0u);
  EXPECT_TRUE(family->securityStats().textPathMeasurementWorkRejected);
}

TEST(TextEngineTest, TextPathStretchKeepsCombiningMarkInBaseClusterFrame) {
  Registry registry;
  FontManager fontManager(registry);
  const FontHandle font = LoadResvgFont(fontManager, "NotoSans-Regular.ttf", "Noto Sans");
  ASSERT_TRUE(static_cast<bool>(font));
  const std::string value = "q\xCC\x81";
  TextBackendFull backend(fontManager, registry);
  const auto shaped =
      backend.shapeRun(font, 24.0f, value, 0, value.size(), false, FontVariant::Normal, false);
  ASSERT_THAT(shaped.glyphs, SizeIs(2));
  components::ComputedTextComponent text;
  auto span = MakeSpan(value);
  span.pathSpline = PathBuilder()
                        .moveTo(Vector2d(0.0, 0.0))
                        .curveTo(Vector2d(0.0, 100.0), Vector2d(100.0, 100.0), Vector2d(100.0, 0.0))
                        .build();
  span.textPathMethod = components::TextPathMethod::Stretch;
  text.spans.push_back(std::move(span));
  TextLayoutParams params = MakeTextParams(24.0);
  params.fontFamilies = {RcString("Noto Sans")};
  TextEngine engine(fontManager, registry,
                    std::make_unique<TextBackendFull>(fontManager, registry));

  const auto runs = engine.layout(text, params);

  ASSERT_THAT(runs, SizeIs(1));
  ASSERT_THAT(runs[0].glyphs, SizeIs(2));
  const TextGlyph& base = runs[0].glyphs[0];
  const TextGlyph& mark = runs[0].glyphs[1];
  ASSERT_TRUE(base.textPathOrigin);
  ASSERT_TRUE(mark.textPathOrigin);
  EXPECT_DOUBLE_EQ(mark.xAdvance, 0.0);
  EXPECT_NEAR(*mark.textPathOrigin - *base.textPathOrigin,
              shaped.glyphs[0].xAdvance + shaped.glyphs[1].xOffset - shaped.glyphs[0].xOffset,
              1e-6);
  EXPECT_NEAR(mark.textPathNormalOffset - base.textPathNormalOffset,
              shaped.glyphs[1].yOffset - shaped.glyphs[0].yOffset, 1e-6);
}

TEST(TextEngineTest, TextPathStretchMappingStopsAtItsOwningRunRange) {
  Registry registry;
  FontManager fontManager(registry);
  components::ComputedTextComponent text;
  const Path path = PathBuilder().moveTo(Vector2d(0.0, 0.0)).lineTo(Vector2d(200.0, 0.0)).build();
  auto stretched = MakeSpan("A");
  stretched.pathSpline = path;
  stretched.textPathSourceEntity = registry.create();
  stretched.textPathMethod = components::TextPathMethod::Stretch;
  auto flat = MakeSpan("B");
  auto aligned = MakeSpan("C");
  aligned.pathSpline = path;
  aligned.textPathSourceEntity = registry.create();
  text.spans = {std::move(stretched), std::move(flat), std::move(aligned)};

  TextEngine engine(fontManager, registry);
  const auto runs = engine.layout(text, MakeTextParams(24.0));

  ASSERT_THAT(runs, SizeIs(3));
  EXPECT_TRUE(runs[0].stretchedTextPath);
  EXPECT_FALSE(runs[1].stretchedTextPath);
  EXPECT_FALSE(runs[2].stretchedTextPath);
}

TEST(TextEngineTest, TextPathTspanCoordinatesAffectPathLocalPlacement) {
  Registry registry;
  FontManager fontManager(registry);
  TextEngine engine(fontManager, registry);

  ASSERT_TRUE(static_cast<bool>(LoadResvgFont(fontManager, "NotoSans-Regular.ttf", "Noto Sans")));

  components::ComputedTextComponent text;
  auto span1 = MakeSpan("Some ");
  auto span2 = MakeSpan("long");
  span2.startsNewChunk = false;
  auto span3 = MakeSpan(" text");
  span3.startsNewChunk = false;

  Path path = PathBuilder().moveTo(Vector2d(0.0, 0.0)).lineTo(Vector2d(200.0, 0.0)).build();

  span1.pathSpline = path;
  span1.textPathSourceEntity = Entity{1};
  span2.pathSpline = path;
  span2.textPathSourceEntity = Entity{1};
  span3.pathSpline = path;
  span3.textPathSourceEntity = Entity{1};

  span2.xList = {Lengthd(10.0, Lengthd::Unit::None)};
  span2.yList = {Lengthd(20.0, Lengthd::Unit::None)};
  span3.dxList = {Lengthd(5.0, Lengthd::Unit::None)};
  span3.dyList = {Lengthd(-10.0, Lengthd::Unit::None)};

  text.spans.push_back(std::move(span1));
  text.spans.push_back(std::move(span2));
  text.spans.push_back(std::move(span3));

  TextLayoutParams params = MakeTextParams(24.0);
  params.fontFamilies = {RcString("Noto Sans")};
  const auto runs = engine.layout(text, params);

  ASSERT_THAT(runs, ElementsAre(RunGlyphsAre(Not(IsEmpty())), RunGlyphsAre(Not(IsEmpty())),
                                RunGlyphsAre(Not(IsEmpty()))));

  EXPECT_THAT(runs[1].glyphs, FirstGlyphMatches(AllOf(GlyphXPositionIs(Gt(5.0)),
                                                      GlyphYPositionIs(DoubleNear(0.0, 1.0)))));
  const double secondSpanFirstGlyphX = runs[1].glyphs.front().xPosition;
  EXPECT_THAT(runs[2].glyphs, FirstGlyphMatches(AllOf(GlyphXPositionIs(Gt(secondSpanFirstGlyphX)),
                                                      GlyphYPositionIs(DoubleNear(-10.0, 1e-6)))));
}

// This exact Latin case preserves the e-x kerning result across a paint-only tspan boundary.
TEST(TextEngineTest, FullBackendPaintOnlySplitMatchesUnsplitGlyphPositions) {
  Registry registry;
  FontManager fontManager(registry);
  TextEngine engine(fontManager, registry);

  ASSERT_TRUE(static_cast<bool>(LoadResvgFont(fontManager, "NotoSans-Regular.ttf", "Noto Sans")));

  components::ComputedTextComponent unsplitText;
  unsplitText.spans.push_back(MakeSpan("Text"));

  components::ComputedTextComponent splitText;
  splitText.spans.push_back(MakeSpan("Te"));
  auto trailingSpan = MakeSpan("xt");
  trailingSpan.startsNewChunk = false;
  trailingSpan.paintOrder.order = {PaintComponent::Stroke, PaintComponent::Fill,
                                   PaintComponent::Markers};
  splitText.spans.push_back(std::move(trailingSpan));

  TextLayoutParams params = MakeTextParams(64.0);
  params.fontFamilies = {RcString("Noto Sans")};
  const auto unsplitRuns = engine.layout(unsplitText, params);
  const auto splitRuns = engine.layout(splitText, params);

  ASSERT_THAT(unsplitRuns, ElementsAre(RunGlyphsAre(SizeIs(4))));
  ASSERT_THAT(splitRuns, ElementsAre(RunGlyphsAre(SizeIs(2)), RunGlyphsAre(SizeIs(2))));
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
    ASSERT_THAT(unsplitOutline.commands(), Not(IsEmpty()));
    ASSERT_THAT(splitOutline.commands(), Not(IsEmpty()));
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
    EXPECT_THAT(splitBounds, BoxEq(Vector2Eq(DoubleNear(unsplitBounds.topLeft.x, 1e-9),
                                             DoubleNear(unsplitBounds.topLeft.y, 1e-9)),
                                   Vector2Eq(DoubleNear(unsplitBounds.bottomRight.x, 1e-9),
                                             DoubleNear(unsplitBounds.bottomRight.y, 1e-9))))
        << glyphIndex;
  }
}

TEST(TextEngineTest, TextAfterTextPathStartsAtGeometricEndpoint) {
  Registry registry;
  FontManager fontManager(registry);
  TextEngine engine(fontManager, registry);

  ASSERT_TRUE(static_cast<bool>(LoadResvgFont(fontManager, "NotoSans-Regular.ttf", "Noto Sans")));

  components::ComputedTextComponent text;
  auto pathSpan = MakeSpan("Some");
  auto trailingSpan = MakeSpan(" tail");
  trailingSpan.startsNewChunk = false;

  Path path = PathBuilder().moveTo(Vector2d(0.0, 0.0)).lineTo(Vector2d(200.0, 0.0)).build();
  pathSpan.pathSpline = path;
  pathSpan.textPathSourceEntity = Entity{1};

  text.spans.push_back(std::move(pathSpan));
  text.spans.push_back(std::move(trailingSpan));

  TextLayoutParams params = MakeTextParams(24.0);
  params.fontFamilies = {RcString("Noto Sans")};
  const auto runs = engine.layout(text, params);

  ASSERT_THAT(runs, ElementsAre(RunGlyphsAre(Not(IsEmpty())), RunGlyphsAre(Not(IsEmpty()))));
  const double lastPathGlyphX = runs[0].glyphs.back().xPosition;
  EXPECT_THAT(runs[1].glyphs,
              FirstGlyphMatches(GlyphXPositionIs(AllOf(Gt(lastPathGlyphX), DoubleEq(200.0)))));
}

// End-to-end (engine.layout) coverage of the SVG2 inline-size auto-flow path, exercising the
// property → TextLayoutParams::inlineSizePx → wrap dispatch, including line-height derived from
// the backend's vertical metrics. The ScriptedTextBackend gives each glyph a 10px advance and a
// 20px normal line-height at font-size 20 ((ascent 1000 - descent -200) * (20/1200) = 20).
namespace {

// Distinct, rounded glyph baseline Y values across all runs, sorted ascending.
std::vector<long> DistinctBaselines(const std::vector<TextRun>& runs) {
  std::vector<long> ys;
  for (const auto& run : runs) {
    for (const auto& g : run.glyphs) {
      ys.push_back(std::lround(g.yPosition));
    }
  }
  std::sort(ys.begin(), ys.end());
  ys.erase(std::unique(ys.begin(), ys.end()), ys.end());
  return ys;
}

}  // namespace

TEST(TextEngineTest, InlineSizeUnsetKeepsSingleLine) {
  Registry registry;
  FontManager fontManager(registry);
  TextEngine engine = MakeScriptedEngine(registry, fontManager);

  components::ComputedTextComponent text;
  text.spans.push_back(MakeSpan("aaa bbb ccc"));

  TextLayoutParams params = MakeTextParams(20.0);  // inlineSizePx defaults to 0 (no wrapping).
  const auto runs = engine.layout(text, params);

  EXPECT_THAT(DistinctBaselines(runs), SizeIs(1));
}

TEST(TextEngineTest, InlineSizeWrapsIntoStackedLines) {
  Registry registry;
  FontManager fontManager(registry);
  TextEngine engine = MakeScriptedEngine(registry, fontManager);

  components::ComputedTextComponent text;
  text.spans.push_back(MakeSpan("aaa bbb ccc"));

  TextLayoutParams params = MakeTextParams(20.0);
  params.inlineSizePx = 45.0;  // Each 3-glyph word (~32px) fits alone; two words do not.
  const auto runs = engine.layout(text, params);

  // Three words → three stacked baselines spaced by the 20px line-height.
  const auto baselines = DistinctBaselines(runs);
  ASSERT_THAT(baselines, SizeIs(3));
  EXPECT_EQ(baselines[1] - baselines[0], 20);
  EXPECT_EQ(baselines[2] - baselines[1], 20);
}

TEST(TextEngineTest, InlineSizeLargeMeasureDoesNotWrap) {
  Registry registry;
  FontManager fontManager(registry);
  TextEngine engine = MakeScriptedEngine(registry, fontManager);

  components::ComputedTextComponent text;
  text.spans.push_back(MakeSpan("aaa bbb ccc"));

  TextLayoutParams params = MakeTextParams(20.0);
  params.inlineSizePx = 1000.0;  // Everything fits on one line.
  const auto runs = engine.layout(text, params);

  EXPECT_THAT(DistinctBaselines(runs), SizeIs(1));
}

TEST(TextEngineTest, WhiteSpaceControlsSoftWrap) {
  for (const auto mode : {WhiteSpace::Normal, WhiteSpace::Pre, WhiteSpace::Nowrap,
                          WhiteSpace::PreWrap, WhiteSpace::BreakSpaces, WhiteSpace::PreLine}) {
    SCOPED_TRACE(testing::PrintToString(mode));
    Registry registry;
    FontManager fontManager(registry);
    TextEngine engine = MakeScriptedEngine(registry, fontManager);
    components::ComputedTextComponent text;
    auto span = MakeSpan("aaa bbb ccc");
    span.whiteSpace = mode;
    text.spans.push_back(std::move(span));
    auto params = MakeTextParams(20.0);
    params.inlineSizePx = 45.0;
    EXPECT_THAT(DistinctBaselines(engine.layout(text, params)),
                SizeIs(AllowsSoftWrap(mode) ? 3 : 1));
  }
}

TEST(TextEngineTest, WhiteSpacePreservesForcedBreaksWithoutInlineSize) {
  for (const auto mode :
       {WhiteSpace::Pre, WhiteSpace::PreWrap, WhiteSpace::BreakSpaces, WhiteSpace::PreLine}) {
    SCOPED_TRACE(testing::PrintToString(mode));
    Registry registry;
    FontManager fontManager(registry);
    TextEngine engine = MakeScriptedEngine(registry, fontManager);
    components::ComputedTextComponent text;
    auto span = MakeSpan("A\n\nB");
    span.whiteSpace = mode;
    text.spans.push_back(std::move(span));
    const auto runs = engine.layout(text, MakeTextParams(20.0));
    ASSERT_THAT(runs, SizeIs(1));
    ASSERT_THAT(runs[0].glyphs, SizeIs(4));
    EXPECT_THAT(runs[0].glyphs[3].yPosition - runs[0].glyphs[0].yPosition, DoubleNear(40.0, 1e-5));
    EXPECT_THAT(runs[0].glyphs[3].xPosition, DoubleEq(runs[0].glyphs[0].xPosition));
    EXPECT_THAT(runs[0].glyphs[1].xAdvance, DoubleEq(0.0));
  }
}

TEST(TextEngineTest, WhiteSpaceBreakSpacesWrapsInsideSpaceRun) {
  Registry registry;
  FontManager fontManager(registry);
  TextEngine engine = MakeScriptedEngine(registry, fontManager);
  auto params = MakeTextParams(20.0);
  params.inlineSizePx = 25.0;
  components::ComputedTextComponent text;
  auto span = MakeSpan("A    B");
  span.whiteSpace = WhiteSpace::PreWrap;
  text.spans.push_back(span);
  const auto preWrap = engine.layout(text, params);
  text.spans[0].whiteSpace = WhiteSpace::BreakSpaces;
  const auto breakSpaces = engine.layout(text, params);
  EXPECT_THAT(DistinctBaselines(preWrap), SizeIs(2));
  EXPECT_THAT(DistinctBaselines(breakSpaces), SizeIs(3));
  EXPECT_THAT(breakSpaces[0].glyphs[2].yPosition, Gt(breakSpaces[0].glyphs[1].yPosition));
}

TEST(TextEngineTest, WhiteSpaceTabUsesEightSpaceStops) {
  Registry registry;
  FontManager fontManager(registry);
  TextEngine engine = MakeScriptedEngine(registry, fontManager);
  components::ComputedTextComponent text;
  auto span = MakeSpan("A\tB");
  span.whiteSpace = WhiteSpace::Pre;
  text.spans.push_back(span);
  const auto tab = engine.layout(text, MakeTextParams(20.0));
  text.spans[0] = MakeSpan("A B");
  text.spans[0].whiteSpace = WhiteSpace::Pre;
  const auto space = engine.layout(text, MakeTextParams(20.0));
  ASSERT_THAT(tab, SizeIs(1));
  ASSERT_THAT(tab[0].glyphs, SizeIs(3));
  ASSERT_THAT(space, SizeIs(1));
  ASSERT_THAT(space[0].glyphs, SizeIs(3));
  EXPECT_THAT(tab[0].glyphs[2].xPosition, DoubleEq(space[0].glyphs[1].xAdvance * 8.0 + 1.0));
}

TEST(TextEngineTest, WhiteSpaceForcedBreakContinuesAcrossRuns) {
  Registry registry;
  FontManager fontManager(registry);
  TextEngine engine = MakeScriptedEngine(registry, fontManager);
  components::ComputedTextComponent text;
  for (const auto* contents : {"A\n", "B", "\nC"}) {
    auto span = MakeSpan(contents);
    span.whiteSpace = WhiteSpace::Pre;
    span.startsNewChunk = false;
    text.spans.push_back(span);
  }
  const auto runs = engine.layout(text, MakeTextParams(20.0));
  ASSERT_THAT(runs, SizeIs(3));
  EXPECT_THAT(runs[1].glyphs,
              ElementsAre(testing::AllOf(GlyphXPositionIs(DoubleEq(0.0)),
                                         GlyphYPositionIs(DoubleNear(20.0, 1e-5)))));
  ASSERT_THAT(runs[2].glyphs, SizeIs(2));
  EXPECT_THAT(runs[2].glyphs[1].xPosition, DoubleEq(0.0));
  EXPECT_THAT(runs[2].glyphs[1].yPosition, DoubleNear(40.0, 1e-5));
}

TEST(TextEngineTest, WhiteSpaceVerticalForcedBreaksAndTabs) {
  for (const auto writingMode : {WritingMode::VerticalRl, WritingMode::VerticalLr}) {
    Registry registry;
    FontManager fontManager(registry);
    TextEngine engine = MakeScriptedEngine(registry, fontManager);
    components::ComputedTextComponent text;
    auto span = MakeSpan("A\tB\nC");
    span.whiteSpace = WhiteSpace::Pre;
    span.textOrientation = TextOrientation::Upright;
    text.spans.push_back(span);
    auto params = MakeTextParams(20.0);
    params.writingMode = writingMode;
    const auto runs = engine.layout(text, params);
    ASSERT_THAT(runs, SizeIs(1));
    ASSERT_THAT(runs[0].glyphs, SizeIs(5));
    EXPECT_THAT(runs[0].glyphs[1].yAdvance, Gt(12.0));
    EXPECT_THAT(runs[0].glyphs[4].yPosition, DoubleEq(runs[0].glyphs[0].yPosition));
    EXPECT_THAT(runs[0].glyphs[4].xPosition - runs[0].glyphs[0].xPosition,
                DoubleNear(writingMode == WritingMode::VerticalRl ? -20.0 : 20.0, 1e-5));
  }
}

TEST(TextEngineTest, WhiteSpaceFlatForcedBreakSurvivesTextPathSibling) {
  Registry registry;
  FontManager fontManager(registry);
  TextEngine engine = MakeScriptedEngine(registry, fontManager);
  components::ComputedTextComponent text;
  auto pathSpan = MakeSpan("X");
  pathSpan.pathSpline = PathBuilder().moveTo({0, 0}).lineTo({200, 0}).build();
  text.spans.push_back(pathSpan);
  auto flatSpan = MakeSpan("A\nB");
  flatSpan.whiteSpace = WhiteSpace::Pre;
  text.spans.push_back(flatSpan);
  const auto runs = engine.layout(text, MakeTextParams(20.0));
  ASSERT_THAT(runs, SizeIs(2));
  ASSERT_THAT(runs[0].glyphs, SizeIs(1));
  ASSERT_THAT(runs[1].glyphs, SizeIs(3));
  EXPECT_THAT(runs[1].glyphs[2].yPosition - runs[1].glyphs[0].yPosition, DoubleNear(20.0, 1e-5));
  EXPECT_THAT(runs[1].glyphs[2].xPosition, DoubleEq(runs[1].glyphs[0].xPosition));
}

class TabStopTextBackend : public ScriptedTextBackend {
public:
  TabStopTextBackend(double leadingAdvance, double zeroAdvance)
      : leadingAdvance_(leadingAdvance), zeroAdvance_(zeroAdvance) {}

  ShapedRun shapeRun(FontHandle font, float size, std::string_view text, size_t offset,
                     size_t length, bool vertical, FontVariant variant,
                     bool logical) const override {
    auto run =
        ScriptedTextBackend::shapeRun(font, size, text, offset, length, vertical, variant, logical);
    for (auto& glyph : run.glyphs) {
      if (text[glyph.cluster] == 'A') {
        glyph.xAdvance = leadingAdvance_;
      } else if (text[glyph.cluster] == '0') {
        glyph.xAdvance = zeroAdvance_;
      }
    }
    return run;
  }

private:
  double leadingAdvance_;
  double zeroAdvance_;
};

TEST(TextEngineTest, WhiteSpaceTabSkipsStopCloserThanHalfCh) {
  Registry registry;
  FontManager fontManager(registry);
  TextEngine engine(fontManager, registry, std::make_unique<TabStopTextBackend>(76.5, 10));
  components::ComputedTextComponent text;
  auto span = MakeSpan("A\tB");
  span.whiteSpace = WhiteSpace::Pre;
  text.spans.push_back(span);
  const auto runs = engine.layout(text, MakeTextParams(20.0));
  ASSERT_THAT(runs, SizeIs(1));
  ASSERT_THAT(runs[0].glyphs, SizeIs(3));
  EXPECT_THAT(runs[0].glyphs[1].xAdvance, Gt(80.0));
}

TEST(TextEngineTest, WhiteSpacePreWrapCountsSpacesBeforeForcedBreakForAnchor) {
  Registry registry;
  FontManager fontManager(registry);
  TextEngine engine = MakeScriptedEngine(registry, fontManager);
  components::ComputedTextComponent text;
  auto span = MakeSpan("A \nB");
  span.whiteSpace = WhiteSpace::PreWrap;
  span.textAnchor = TextAnchor::End;
  text.spans.push_back(span);
  auto params = MakeTextParams(20.0);
  params.textAnchor = TextAnchor::End;
  params.inlineSizePx = 200.0;
  const auto runs = engine.layout(text, params);
  ASSERT_THAT(runs, SizeIs(1));
  ASSERT_THAT(runs[0].glyphs, SizeIs(4));
  EXPECT_THAT(runs[0].glyphs[1].xPosition + runs[0].glyphs[1].xAdvance, DoubleEq(0.0));
  EXPECT_THAT(runs[0].glyphs[0].xPosition, testing::Lt(runs[0].glyphs[3].xPosition));
}

TEST(TextEngineTest, WhiteSpaceCommonAncestorControlsSpanBoundaryBreak) {
  for (const auto common : {WhiteSpace::Normal, WhiteSpace::Nowrap}) {
    Registry registry;
    FontManager fontManager(registry);
    TextEngine engine = MakeScriptedEngine(registry, fontManager);
    components::ComputedTextComponent text;
    auto first = MakeSpan("AA ");
    first.whiteSpace = WhiteSpace::Normal;
    first.boundaryWhiteSpace = common;
    text.spans.push_back(first);
    text.spans.push_back(MakeSpan("BB"));
    auto params = MakeTextParams(20.0);
    params.inlineSizePx = 30.0;
    EXPECT_THAT(DistinctBaselines(engine.layout(text, params)),
                SizeIs(common == WhiteSpace::Normal ? 2 : 1));
  }
}

TEST(TextEngineTest, WhiteSpaceTextPathControlsShapeAsBlanks) {
  Registry registry;
  FontManager fontManager(registry);
  TextEngine engine = MakeScriptedEngine(registry, fontManager);
  components::ComputedTextComponent text;
  auto span = MakeSpan("A\n\tB");
  span.whiteSpace = WhiteSpace::Pre;
  span.pathSpline = PathBuilder().moveTo({0, 0}).lineTo({200, 0}).build();
  text.spans.push_back(span);
  const auto runs = engine.layout(text, MakeTextParams(20.0));
  ASSERT_THAT(runs, SizeIs(1));
  ASSERT_THAT(runs[0].glyphs, SizeIs(4));
  EXPECT_THAT(runs[0].glyphs[1].glyphIndex, testing::Eq(static_cast<int>(' ') + 1));
  EXPECT_THAT(runs[0].glyphs[2].glyphIndex, testing::Eq(static_cast<int>(' ') + 1));
}

TEST(TextEngineTest, WhiteSpaceTabRetainsTextLengthAndAnchor) {
  for (bool onSpan : {false, true}) {
    Registry registry;
    FontManager fontManager(registry);
    TextEngine engine = MakeScriptedEngine(registry, fontManager);
    components::ComputedTextComponent text;
    auto span = MakeSpan("A\tB");
    span.whiteSpace = WhiteSpace::Pre;
    span.textAnchor = TextAnchor::End;
    auto params = MakeTextParams(20.0);
    params.textAnchor = TextAnchor::End;
    if (onSpan) {
      span.textLength = Lengthd(100.0);
      span.lengthAdjust = LengthAdjust::SpacingAndGlyphs;
    } else {
      params.textLength = Lengthd(100.0);
      params.lengthAdjust = LengthAdjust::SpacingAndGlyphs;
    }
    text.spans.push_back(span);
    const auto runs = engine.layout(text, params);
    ASSERT_THAT(runs, SizeIs(1));
    ASSERT_THAT(runs[0].glyphs, SizeIs(3));
    const auto& first = runs[0].glyphs.front();
    const auto& last = runs[0].glyphs.back();
    EXPECT_THAT(last.xPosition + last.xAdvance - first.xPosition, DoubleNear(100.0, 1e-5));
    EXPECT_THAT(last.xPosition + last.xAdvance, DoubleNear(0.0, 1e-5));
  }
}

TEST(TextEngineTest, WhiteSpaceTabMinimumUsesZeroAdvanceRatherThanSpace) {
  Registry registry;
  FontManager fontManager(registry);
  TextEngine engine(fontManager, registry, std::make_unique<TabStopTextBackend>(72, 20));
  components::ComputedTextComponent text;
  auto span = MakeSpan("A\tB");
  span.whiteSpace = WhiteSpace::Pre;
  text.spans.push_back(span);
  const auto runs = engine.layout(text, MakeTextParams(20.0));
  ASSERT_THAT(runs, SizeIs(1));
  ASSERT_THAT(runs[0].glyphs, SizeIs(3));
  EXPECT_THAT(runs[0].glyphs[1].xAdvance, DoubleEq(87.0));
}

/// Draws a wider zero at a `wdth` of 151 or when upright, and reports sideways advances on the x
/// axis.
class VariableZeroTextBackend : public TabStopTextBackend {
public:
  VariableZeroTextBackend() : TabStopTextBackend(/*leadingAdvance=*/72, /*zeroAdvance=*/10) {}

  ShapedRun shapeRunWithVariations(FontHandle font, float size, std::string_view text,
                                   size_t offset, size_t length, bool vertical,
                                   TextOrientation orientation, FontVariant variant, bool logical,
                                   const VariationRequest& variations) const override {
    auto run = TabStopTextBackend::shapeRunWithVariations(
        font, size, text, offset, length, vertical, orientation, variant, logical, variations);
    for (auto& glyph : run.glyphs) {
      const bool upright = vertical && orientation == TextOrientation::Upright;
      if (text[glyph.cluster] == '0' && (upright || variations.settings.value(kWidth) == 151.0)) {
        glyph.xAdvance = 20.0;
      }
      if (vertical) {
        glyph.yAdvance = 0.0;
      }
      if (upright) {
        std::swap(glyph.xAdvance, glyph.yAdvance);
      }
    }
    return run;
  }

  static constexpr uint32_t kWidth = 0x77647468u;
};

TEST(TextEngineTest, WhiteSpaceTabMinimumUsesTheVariableInstanceAndOrientation) {
  const auto tabAdvance = [](double width, WritingMode mode, TextOrientation orientation) {
    Registry registry;
    FontManager fontManager(registry);
    TextEngine engine(fontManager, registry, std::make_unique<VariableZeroTextBackend>());
    components::ComputedTextComponent text;
    auto span = MakeSpan("A\tB");
    span.whiteSpace = WhiteSpace::Pre;
    span.textOrientation = orientation;
    EXPECT_THAT(span.fontVariationSettings.set(VariableZeroTextBackend::kWidth, width),
                testing::IsTrue());
    text.spans.push_back(span);
    auto params = MakeTextParams(20.0);
    params.writingMode = mode;
    const auto runs = engine.layout(text, params);
    EXPECT_THAT(runs, ElementsAre(RunGlyphsAre(SizeIs(3))));
    if (runs.size() != 1 || runs[0].glyphs.size() != 3) {
      return -1.0;
    }
    const TextGlyph& tab = runs[0].glyphs[1];
    return isVertical(mode) ? tab.yAdvance : tab.xAdvance;
  };
  // The next stop is more than half of a narrow zero away, but less than half of a wide one. The
  // scripted kerning after the first letter is 1 pixel in horizontal text and 2 in vertical text.
  for (const WritingMode mode : {WritingMode::HorizontalTb, WritingMode::VerticalRl}) {
    SCOPED_TRACE(testing::Message() << mode);
    const double nextStop = isVertical(mode) ? 6.0 : 7.0;
    EXPECT_THAT(tabAdvance(100.0, mode, TextOrientation::Mixed), DoubleEq(nextStop));
    EXPECT_THAT(tabAdvance(151.0, mode, TextOrientation::Mixed), DoubleEq(nextStop + 80.0));
  }
  // An upright zero is as wide as the wide one here. Horizontal text has no upright zero.
  EXPECT_THAT(tabAdvance(100.0, WritingMode::VerticalRl, TextOrientation::Upright), DoubleEq(86.0));
  EXPECT_THAT(tabAdvance(100.0, WritingMode::VerticalRl, TextOrientation::Sideways), DoubleEq(6.0));
  EXPECT_THAT(tabAdvance(100.0, WritingMode::HorizontalTb, TextOrientation::Upright),
              DoubleEq(7.0));
}

TEST(TextEngineTest, WrappedNestedSpanOwnsLineAnchors) {
  for (auto mode : {WritingMode::HorizontalTb, WritingMode::VerticalRl, WritingMode::VerticalLr}) {
    for (auto anchor : {TextAnchor::Start, TextAnchor::Middle, TextAnchor::End}) {
      SCOPED_TRACE(testing::Message() << mode << " " << anchor);
      Registry registry;
      FontManager fonts(registry);
      TextEngine engine = MakeScriptedEngine(registry, fonts);
      components::ComputedTextComponent text;
      text.spans.push_back(MakeSpan(""));
      auto span = MakeSpan(isVertical(mode) ? "\xe7\x95\x8c\n\xe7\x95\x8c\xe7\x95\x8c" : "A\nBB");
      span.whiteSpace = WhiteSpace::Pre;
      span.textAnchor = anchor;
      span.textOrientation = TextOrientation::Upright;
      text.spans.push_back(span);
      auto params = MakeTextParams(20);
      params.writingMode = mode;
      params.textAnchor = anchor == TextAnchor::Start ? TextAnchor::End : TextAnchor::Start;
      const auto runs = engine.layout(text, params);
      ASSERT_THAT(runs, SizeIs(2));
      ASSERT_THAT(runs[1].glyphs, SizeIs(4));
      const auto pen = [mode](const TextGlyph& g) {
        return isVertical(mode) ? g.yPosition - g.verticalOriginOffset : g.xPosition;
      };
      const double advance = isVertical(mode) ? 12 : 10;
      const double kern = isVertical(mode) ? 2 : 1;
      const double factor = anchor == TextAnchor::Start    ? 0
                            : anchor == TextAnchor::Middle ? 0.5
                                                           : 1;
      EXPECT_THAT(pen(runs[1].glyphs[0]), DoubleNear(-factor * advance, 1e-5));
      EXPECT_THAT(pen(runs[1].glyphs[2]), DoubleNear(-factor * (2 * advance + kern), 1e-5));
    }
  }
}

TEST(TextEngineTest, WrappedLineUsesFirstSpanAnchorWithoutShearingMixedSpans) {
  Registry registry;
  FontManager fonts(registry);
  TextEngine engine = MakeScriptedEngine(registry, fonts);
  components::ComputedTextComponent text;
  auto first = MakeSpan("A");
  first.whiteSpace = WhiteSpace::Pre;
  first.textAnchor = TextAnchor::End;
  auto second = MakeSpan("B\nCC");
  second.whiteSpace = WhiteSpace::Pre;
  second.startsNewChunk = false;
  second.textAnchor = TextAnchor::Middle;
  text.spans = {first, second};
  const auto runs = engine.layout(text, MakeTextParams(20));
  ASSERT_THAT(runs, SizeIs(2));
  ASSERT_THAT(runs[0].glyphs, SizeIs(1));
  ASSERT_THAT(runs[1].glyphs, SizeIs(4));
  EXPECT_THAT(runs[0].glyphs[0].xPosition, DoubleNear(-23, 1e-5));
  EXPECT_THAT(runs[1].glyphs[0].xPosition, DoubleNear(-10, 1e-5));
  EXPECT_THAT(runs[1].glyphs[2].xPosition, DoubleNear(-10.5, 1e-5));
}

TEST(TextEngineTest, WrappedExplicitPositionStartsIndependentAnchorChunk) {
  for (auto mode : {WritingMode::HorizontalTb, WritingMode::VerticalRl, WritingMode::VerticalLr}) {
    SCOPED_TRACE(testing::PrintToString(mode));
    Registry registry;
    FontManager fonts(registry);
    TextEngine engine = MakeScriptedEngine(registry, fonts);
    components::ComputedTextComponent text;
    auto first = MakeSpan("A");
    first.whiteSpace = WhiteSpace::Pre;
    first.textAnchor = TextAnchor::Middle;
    first.textOrientation = TextOrientation::Upright;
    auto second = MakeSpan("BC\nD");
    second.whiteSpace = WhiteSpace::Pre;
    second.textAnchor = TextAnchor::End;
    second.textOrientation = TextOrientation::Upright;
    if (isVertical(mode)) {
      second.yList = {Lengthd(100)};
    } else {
      second.xList = {Lengthd(100)};
    }
    text.spans = {first, second};
    auto params = MakeTextParams(20);
    params.writingMode = mode;
    const auto runs = engine.layout(text, params);
    ASSERT_THAT(runs, SizeIs(2));
    ASSERT_THAT(runs[0].glyphs, SizeIs(1));
    ASSERT_THAT(runs[1].glyphs, SizeIs(4));
    const auto pen = [mode](const TextGlyph& glyph) {
      return isVertical(mode) ? glyph.yPosition - glyph.verticalOriginOffset : glyph.xPosition;
    };
    const double advance = isVertical(mode) ? 12 : 10;
    const double kern = isVertical(mode) ? 2 : 1;
    EXPECT_THAT(pen(runs[0].glyphs[0]), DoubleNear(-advance / 2, 1e-5));
    EXPECT_THAT(pen(runs[1].glyphs[0]), DoubleNear(100 - 2 * advance - kern, 1e-5));
    EXPECT_THAT(pen(runs[1].glyphs[1]), DoubleNear(100 - advance, 1e-5));
    EXPECT_THAT(pen(runs[1].glyphs[3]) + advance, DoubleNear(100, 1e-5));
  }
}

TEST(TextEngineTest, WrappedEmptyLinesDoNotSelectTheFollowingAnchor) {
  Registry registry;
  FontManager fonts(registry);
  TextEngine engine = MakeScriptedEngine(registry, fonts);
  components::ComputedTextComponent text;
  auto breaks = MakeSpan("\n\n");
  breaks.whiteSpace = WhiteSpace::Pre;
  breaks.textAnchor = TextAnchor::Start;
  auto visible = MakeSpan("BB");
  visible.whiteSpace = WhiteSpace::Pre;
  visible.startsNewChunk = false;
  visible.textAnchor = TextAnchor::End;
  text.spans = {breaks, visible};
  const auto runs = engine.layout(text, MakeTextParams(20));
  ASSERT_THAT(runs, SizeIs(2));
  ASSERT_THAT(runs[1].glyphs, SizeIs(2));
  EXPECT_THAT(runs[1].glyphs[0].xPosition, DoubleNear(-21, 1e-5));
}

TEST(TextEngineTest, WrappedSoftLineStartsUseTheNewFirstSpanAnchor) {
  Registry registry;
  FontManager fonts(registry);
  TextEngine engine = MakeScriptedEngine(registry, fonts);
  components::ComputedTextComponent text;
  auto first = MakeSpan("A ");
  first.textAnchor = TextAnchor::End;
  auto second = MakeSpan("BB");
  second.startsNewChunk = false;
  second.textAnchor = TextAnchor::Middle;
  text.spans = {first, second};
  auto params = MakeTextParams(20);
  params.inlineSizePx = 30;
  const auto runs = engine.layout(text, params);
  ASSERT_THAT(runs, SizeIs(2));
  EXPECT_THAT(runs[0].glyphs[0].xPosition, DoubleNear(-10, 1e-5));
  EXPECT_THAT(runs[1].glyphs[0].xPosition, DoubleNear(-10.5, 1e-5));
}

TEST(TextEngineTest, WrappedAnchorMeasuresBothEndsOfNegativeDisplacements) {
  for (auto mode : {WritingMode::HorizontalTb, WritingMode::VerticalRl, WritingMode::VerticalLr}) {
    for (auto anchor : {TextAnchor::Start, TextAnchor::Middle, TextAnchor::End}) {
      SCOPED_TRACE(testing::Message() << mode << " " << anchor);
      Registry registry;
      FontManager fonts(registry);
      TextEngine engine = MakeScriptedEngine(registry, fonts);
      components::ComputedTextComponent text;
      auto span = MakeSpan("AB\nC");
      span.whiteSpace = WhiteSpace::Pre;
      span.textAnchor = anchor;
      span.textOrientation = TextOrientation::Upright;
      if (isVertical(mode)) {
        span.dyList = {std::nullopt, Lengthd(-40)};
      } else {
        span.dxList = {std::nullopt, Lengthd(-30)};
      }
      text.spans.push_back(span);
      auto params = MakeTextParams(20);
      params.writingMode = mode;
      const auto runs = engine.layout(text, params);
      ASSERT_THAT(runs, SizeIs(1));
      ASSERT_THAT(runs[0].glyphs, SizeIs(4));
      const auto pen = [mode](const TextGlyph& glyph) {
        return isVertical(mode) ? glyph.yPosition - glyph.verticalOriginOffset : glyph.xPosition;
      };
      const double minimum = isVertical(mode) ? -26 : -19;
      const double maximum = isVertical(mode) ? 12 : 10;
      const double expected = anchor == TextAnchor::Start ? -minimum
                              : anchor == TextAnchor::End ? -maximum
                                                          : -(minimum + maximum) / 2;
      EXPECT_THAT(pen(runs[0].glyphs[0]), DoubleNear(expected, 1e-5));
      EXPECT_THAT(pen(runs[0].glyphs[1]), DoubleNear(minimum + expected, 1e-5));
    }
  }
}

TEST(TextEngineTest, WrappedEmptyInitialSpanPreservesAddressedLineOrigin) {
  Registry registry;
  FontManager fonts(registry);
  TextEngine engine = MakeScriptedEngine(registry, fonts);
  components::ComputedTextComponent text;
  text.spans.push_back(MakeSpan(""));
  auto span = MakeSpan("AB\nC");
  span.whiteSpace = WhiteSpace::Pre;
  span.textAnchor = TextAnchor::End;
  span.xList = {Lengthd(100)};
  text.spans.push_back(span);
  const auto runs = engine.layout(text, MakeTextParams(20));
  ASSERT_THAT(runs, SizeIs(2));
  ASSERT_THAT(runs[1].glyphs, SizeIs(4));
  EXPECT_THAT(runs[1].glyphs[3].xPosition + runs[1].glyphs[3].xAdvance, DoubleNear(100, 1e-5));
}

TEST(TextEngineTest, WrappedAndOrdinaryAnchorsSharePenExtentRules) {
  for (auto mode : {WritingMode::HorizontalTb, WritingMode::VerticalRl, WritingMode::VerticalLr}) {
    for (auto anchor : {TextAnchor::Start, TextAnchor::Middle, TextAnchor::End}) {
      Registry registry;
      FontManager fonts(registry);
      TextEngine engine = MakeScriptedEngine(registry, fonts);
      components::ComputedTextComponent text;
      auto span = MakeSpan("AB");
      span.whiteSpace = WhiteSpace::Pre;
      span.textAnchor = anchor;
      span.textOrientation = TextOrientation::Upright;
      if (isVertical(mode)) {
        span.dyList = {std::nullopt, Lengthd(-40)};
      } else {
        span.dxList = {std::nullopt, Lengthd(-30)};
      }
      text.spans.push_back(span);
      auto params = MakeTextParams(20);
      params.writingMode = mode;
      const auto ordinary = engine.layout(text, params);
      text.spans[0].text = RcString("AB\nC");
      text.spans[0].end = 4;
      const auto wrapped = engine.layout(text, params);
      ASSERT_THAT(ordinary, SizeIs(1));
      ASSERT_THAT(wrapped, SizeIs(1));
      ASSERT_THAT(ordinary[0].glyphs, SizeIs(2));
      ASSERT_THAT(wrapped[0].glyphs, SizeIs(4));
      for (size_t i = 0; i < 2; ++i) {
        EXPECT_THAT(wrapped[0].glyphs[i].xPosition,
                    DoubleNear(ordinary[0].glyphs[i].xPosition, 1e-5));
        EXPECT_THAT(wrapped[0].glyphs[i].yPosition,
                    DoubleNear(ordinary[0].glyphs[i].yPosition, 1e-5));
      }
    }
  }
}

namespace {

double InlinePen(const TextGlyph& glyph, WritingMode mode) {
  return isVertical(mode) ? glyph.yPosition - glyph.verticalOriginOffset : glyph.xPosition;
}

double InlineAdvance(const TextGlyph& glyph, WritingMode mode) {
  return isVertical(mode) ? glyph.yAdvance : glyph.xAdvance;
}

double BlockPosition(const TextGlyph& glyph, WritingMode mode) {
  return isVertical(mode) ? glyph.xPosition : glyph.yPosition;
}

double AnchorFraction(TextAnchor anchor) {
  return anchor == TextAnchor::Start ? 0 : anchor == TextAnchor::Middle ? 0.5 : 1;
}

components::ComputedTextComponent MakeAxisResetText(WritingMode mode, bool inlineReset,
                                                    bool blockReset, double blockValue) {
  components::ComputedTextComponent text;
  text.spans.push_back(MakeSpan(""));
  auto first = MakeSpan("A\n");
  first.whiteSpace = WhiteSpace::Pre;
  first.textOrientation = TextOrientation::Upright;
  auto second = MakeSpan("B\nC");
  second.whiteSpace = WhiteSpace::Pre;
  second.textOrientation = TextOrientation::Upright;
  auto& inlinePositions = isVertical(mode) ? second.yList : second.xList;
  auto& blockPositions = isVertical(mode) ? second.xList : second.yList;
  if (inlineReset) {
    inlinePositions = {Lengthd(100)};
  }
  if (blockReset) {
    blockPositions = {Lengthd(blockValue)};
  }
  text.spans.push_back(first);
  text.spans.push_back(second);
  return text;
}

components::ComputedTextComponent MakeRelativeShiftText(WritingMode mode, TextAnchor anchor,
                                                        double delta, int sourceLayout) {
  components::ComputedTextComponent text;
  auto span = MakeSpan(sourceLayout == 0 ? "A\nB\nC" : "B\nC");
  span.whiteSpace = WhiteSpace::Pre;
  span.textOrientation = TextOrientation::Upright;
  span.textAnchor = anchor;
  const size_t b = sourceLayout == 0 ? 2 : 0;
  auto& relative = isVertical(mode) ? span.dyList : span.dxList;
  relative.resize(b + 1);
  relative[b] = Lengthd(delta);
  if (sourceLayout != 0) {
    auto prefix = MakeSpan("A\n");
    prefix.whiteSpace = WhiteSpace::Pre;
    prefix.textOrientation = TextOrientation::Upright;
    text.spans.push_back(prefix);
    span.startsNewChunk = sourceLayout == 2;
    if (sourceLayout == 2) {
      (isVertical(mode) ? span.xList : span.yList) = {Lengthd(100)};
    }
  }
  text.spans.push_back(span);
  return text;
}

void SetFixtureTextLength(components::ComputedTextComponent::TextSpan& span,
                          TextLayoutParams& params, int owner) {
  if (owner == 1) {
    params.textLength = Lengthd(200);
    params.lengthAdjust = LengthAdjust::SpacingAndGlyphs;
  } else if (owner == 2) {
    span.textLength = Lengthd(200);
    span.lengthAdjust = LengthAdjust::SpacingAndGlyphs;
  }
}

class WrappedAbsoluteAxisTest : public testing::TestWithParam<std::tuple<WritingMode, int>> {};
class WrappedRelativeShiftTest
    : public testing::TestWithParam<std::tuple<WritingMode, TextAnchor, double, int>> {};
class PreWrapAnchorTest
    : public testing::TestWithParam<std::tuple<WritingMode, TextAnchor, int, double>> {};

}  // namespace

TEST_P(WrappedAbsoluteAxisTest, WrappedAbsoluteAxesRemainIndependentAfterNewline) {
  const auto [mode, axes] = GetParam();
  const bool inlineReset = axes == 1 || axes == 3;
  const bool blockReset = axes != 1;
  const double blockValue = axes == 4 ? 0 : 100;
  Registry registry;
  FontManager fonts(registry);
  TextEngine engine = MakeScriptedEngine(registry, fonts);
  const auto text = MakeAxisResetText(mode, inlineReset, blockReset, blockValue);
  auto params = MakeTextParams(20);
  params.writingMode = mode;
  const auto runs = engine.layout(text, params);
  ASSERT_THAT(runs, SizeIs(3));
  ASSERT_THAT(runs[2].glyphs, SizeIs(3));
  const double delta = mode == WritingMode::VerticalRl ? -20 : 20;
  const double expectedBlock = blockReset ? blockValue : delta;
  for (size_t i : {size_t(0), size_t(2)}) {
    const auto& glyph = runs[2].glyphs[i];
    EXPECT_THAT(InlinePen(glyph, mode), DoubleNear(inlineReset ? 100 : 0, 1e-5));
    EXPECT_THAT(BlockPosition(glyph, mode), DoubleNear(expectedBlock + (i == 2 ? delta : 0), 1e-5));
  }
}

INSTANTIATE_TEST_SUITE_P(AllWritingModes, WrappedAbsoluteAxisTest,
                         testing::Combine(testing::Values(WritingMode::HorizontalTb,
                                                          WritingMode::VerticalRl,
                                                          WritingMode::VerticalLr),
                                          testing::Values(1, 2, 3, 4)));

TEST(TextEngineTest, WrappedAnchorsPreserveVisualClusterOrder) {
  for (auto anchor : {TextAnchor::Start, TextAnchor::Middle, TextAnchor::End}) {
    SCOPED_TRACE(testing::PrintToString(anchor));
    Registry registry;
    FontManager fonts(registry);
    TextEngine engine = MakeScriptedEngine(registry, fonts, true);
    components::ComputedTextComponent text;
    auto span = MakeSpan("AB");
    span.whiteSpace = WhiteSpace::Pre;
    span.textAnchor = anchor;
    text.spans.push_back(span);
    const auto ordinary = engine.layout(text, MakeTextParams(20));
    auto lineBreak = MakeSpan("\n");
    lineBreak.whiteSpace = WhiteSpace::Pre;
    lineBreak.startsNewChunk = false;
    text.spans.push_back(lineBreak);
    span.startsNewChunk = false;
    text.spans.push_back(span);
    const auto wrapped = engine.layout(text, MakeTextParams(20));
    ASSERT_THAT(ordinary, SizeIs(1));
    ASSERT_THAT(ordinary[0].glyphs, SizeIs(2));
    ASSERT_THAT(wrapped, SizeIs(3));
    for (size_t run : {size_t(0), size_t(2)}) {
      ASSERT_THAT(wrapped[run].glyphs, SizeIs(2));
      EXPECT_THAT(wrapped[run].glyphs[0].cluster, testing::Eq(1u));
      EXPECT_THAT(wrapped[run].glyphs[1].cluster, testing::Eq(0u));
      for (size_t i = 0; i < 2; ++i) {
        EXPECT_THAT(wrapped[run].glyphs[i].xPosition,
                    DoubleNear(ordinary[0].glyphs[i].xPosition, 1e-5));
      }
    }
  }
}

TEST(TextEngineTest, WrappedBlockResetIsReappliedAfterSoftWrap) {
  for (auto mode : {WritingMode::HorizontalTb, WritingMode::VerticalRl, WritingMode::VerticalLr}) {
    SCOPED_TRACE(testing::PrintToString(mode));
    Registry registry;
    FontManager fonts(registry);
    TextEngine engine = MakeScriptedEngine(registry, fonts);
    components::ComputedTextComponent text;
    auto first = MakeSpan("A ");
    first.textOrientation = TextOrientation::Upright;
    auto second = MakeSpan("BB");
    second.textOrientation = TextOrientation::Upright;
    if (isVertical(mode)) {
      second.xList = {Lengthd(100)};
    } else {
      second.yList = {Lengthd(100)};
    }
    text.spans = {first, second};
    auto params = MakeTextParams(20);
    params.writingMode = mode;
    params.inlineSizePx = 30;
    const auto runs = engine.layout(text, params);
    ASSERT_THAT(runs, SizeIs(2));
    ASSERT_THAT(runs[1].glyphs, SizeIs(2));
    const auto& glyph = runs[1].glyphs[0];
    EXPECT_THAT(isVertical(mode) ? glyph.xPosition : glyph.yPosition, DoubleNear(100, 1e-5));
    EXPECT_THAT(isVertical(mode) ? glyph.yPosition - glyph.verticalOriginOffset : glyph.xPosition,
                DoubleNear(0, 1e-5));
  }
}

TEST(TextEngineTest, WrappedAnchorQuarantinesOnlyUnrepresentableGroups) {
  for (bool multiline : {false, true}) {
    for (bool separateRuns : {false, true}) {
      SCOPED_TRACE(testing::Message()
                   << "multiline=" << multiline << " separateRuns=" << separateRuns);
      Registry registry;
      FontManager fonts(registry);
      TextEngine engine = MakeScriptedEngine(registry, fonts);
      components::ComputedTextComponent text;
      auto invalid = MakeSpan(multiline ? "AB\n" : "AB");
      invalid.whiteSpace = WhiteSpace::Pre;
      invalid.xList = {Lengthd(1e308)};
      invalid.dxList = {std::nullopt, Lengthd(-1e308)};
      if (separateRuns) {
        auto valid = MakeSpan("C");
        valid.whiteSpace = WhiteSpace::Pre;
        valid.xList = {Lengthd(25)};
        text.spans = {invalid, valid};
      } else {
        invalid.text = RcString(multiline ? "AB\nC" : "ABC");
        invalid.end = invalid.text.size();
        invalid.xList.resize(invalid.text.size());
        invalid.xList.back() = Lengthd(25);
        text.spans = {invalid};
      }
      const auto runs = engine.layout(text, MakeTextParams(20));
      ASSERT_THAT(runs, SizeIs(separateRuns ? 2 : 1));
      if (separateRuns) {
        EXPECT_THAT(runs.front().glyphs, IsEmpty());
      }
      ASSERT_THAT(runs.back().glyphs, SizeIs(1));
      EXPECT_THAT(runs.back().glyphs[0].xPosition, DoubleEq(25));
      EXPECT_THAT(runs.back().glyphs[0].yPosition, DoubleNear(multiline ? 20 : 0, 1e-5));
      EXPECT_THAT(runs.back().glyphs[0].cluster, testing::Eq(separateRuns ? 0u
                                                             : multiline  ? 3u
                                                                          : 2u));
    }
  }
}

TEST(TextEngineTest, RejectedAnchorChunksPreserveAlternatingValidGlyphs) {
  constexpr size_t kChunks = 128;
  std::string source;
  for (size_t i = 0; i < kChunks; ++i) {
    source += "ABC";
  }
  auto span = MakeSpan(source);
  span.xList.resize(source.size());
  span.dxList.resize(source.size());
  std::vector<std::pair<uint32_t, double>> expected;
  for (size_t i = 0; i < kChunks; ++i) {
    span.xList[3 * i] = Lengthd(1e308);
    span.dxList[3 * i + 1] = Lengthd(-1e308);
    span.xList[3 * i + 2] = Lengthd(25.0 + static_cast<double>(i));
    expected.emplace_back(static_cast<uint32_t>(3 * i + 2), 25.0 + static_cast<double>(i));
  }
  Registry registry;
  FontManager fonts(registry);
  TextEngine engine = MakeScriptedEngine(registry, fonts);
  components::ComputedTextComponent text;
  text.spans.push_back(span);
  const auto runs = engine.layout(text, MakeTextParams(20));
  ASSERT_THAT(runs, SizeIs(1));
  std::vector<std::pair<uint32_t, double>> actual;
  for (const auto& glyph : runs[0].glyphs) {
    actual.emplace_back(glyph.cluster, glyph.xPosition);
  }
  EXPECT_THAT(actual, testing::ElementsAreArray(expected));
}

TEST_P(WrappedRelativeShiftTest, WrappedRelativeInlineShiftSurvivesFollowingLines) {
  const auto [mode, anchor, delta, sourceLayout] = GetParam();
  Registry registry;
  FontManager fonts(registry);
  TextEngine engine = MakeScriptedEngine(registry, fonts);
  const auto text = MakeRelativeShiftText(mode, anchor, delta, sourceLayout);
  auto params = MakeTextParams(20);
  params.writingMode = mode;
  const auto runs = engine.layout(text, params);
  const auto& glyphs = runs.back().glyphs;
  ASSERT_THAT(glyphs, SizeIs(sourceLayout == 0 ? 5 : 3));
  const double advance = isVertical(mode) ? 12 : 10;
  const size_t b = sourceLayout == 0 ? 2 : 0;
  for (size_t i : {b, b + 2}) {
    EXPECT_THAT(InlinePen(glyphs[i], mode),
                DoubleNear(delta - AnchorFraction(anchor) * advance, 1e-5));
  }
}

INSTANTIATE_TEST_SUITE_P(
    AllWritingModes, WrappedRelativeShiftTest,
    testing::Combine(testing::Values(WritingMode::HorizontalTb, WritingMode::VerticalRl,
                                     WritingMode::VerticalLr),
                     testing::Values(TextAnchor::Start, TextAnchor::Middle, TextAnchor::End),
                     testing::Values(20.0, -20.0), testing::Values(0, 1, 2)));

TEST_P(PreWrapAnchorTest, SinglePreWrapLineHangsOverflowingSpacesAfterTextLength) {
  const auto [mode, anchor, lengthOwner, measure] = GetParam();
  Registry registry;
  FontManager fonts(registry);
  TextEngine engine = MakeScriptedEngine(registry, fonts);
  components::ComputedTextComponent text;
  auto span = MakeSpan("A  ");
  span.whiteSpace = WhiteSpace::PreWrap;
  span.textAnchor = anchor;
  span.textOrientation = TextOrientation::Upright;
  auto params = MakeTextParams(20);
  params.writingMode = mode;
  params.inlineSizePx = measure;
  SetFixtureTextLength(span, params, lengthOwner);
  text.spans.push_back(span);
  const auto actual = engine.layout(text, params);
  params.inlineSizePx = 0;
  text.spans[0].whiteSpace = WhiteSpace::Pre;
  const auto ordinary = engine.layout(text, params);
  ASSERT_THAT(actual, SizeIs(1));
  ASSERT_THAT(ordinary, SizeIs(1));
  ASSERT_THAT(actual[0].glyphs, SizeIs(3));
  const auto& first = actual[0].glyphs[0];
  const auto& reference = ordinary[0].glyphs[0];
  const double expected = measure == 1 ? -AnchorFraction(anchor) * InlineAdvance(reference, mode)
                                       : InlinePen(reference, mode);
  EXPECT_THAT(InlinePen(first, mode), DoubleNear(expected, 1e-5));
  for (size_t i = 0; i < 3; ++i) {
    EXPECT_THAT(InlineAdvance(actual[0].glyphs[i], mode),
                DoubleNear(InlineAdvance(ordinary[0].glyphs[i], mode), 1e-5));
  }
}

INSTANTIATE_TEST_SUITE_P(
    AllWritingModes, PreWrapAnchorTest,
    testing::Combine(testing::Values(WritingMode::HorizontalTb, WritingMode::VerticalRl,
                                     WritingMode::VerticalLr),
                     testing::Values(TextAnchor::Start, TextAnchor::Middle, TextAnchor::End),
                     testing::Values(0, 1, 2), testing::Values(1.0, 100.0)));

TEST(TextEngineTest, WhiteSpaceTabStopsPrecedeSvgInlineDisplacement) {
  for (auto mode : {WritingMode::HorizontalTb, WritingMode::VerticalRl, WritingMode::VerticalLr}) {
    SCOPED_TRACE(testing::PrintToString(mode));
    Registry registry;
    FontManager fonts(registry);
    TextEngine engine = MakeScriptedEngine(registry, fonts);
    components::ComputedTextComponent text;
    auto span = MakeSpan("A\tB");
    span.whiteSpace = WhiteSpace::Pre;
    span.textOrientation = TextOrientation::Upright;
    auto& relative = isVertical(mode) ? span.dyList : span.dxList;
    relative.resize(3);
    relative[1] = Lengthd(62);
    text.spans.push_back(span);
    auto params = MakeTextParams(20);
    params.writingMode = mode;
    const auto runs = engine.layout(text, params);
    ASSERT_THAT(runs, SizeIs(1));
    ASSERT_THAT(runs[0].glyphs, SizeIs(3));
    const auto& tab = runs[0].glyphs[1];
    const auto& b = runs[0].glyphs[2];
    EXPECT_THAT(isVertical(mode) ? tab.yAdvance : tab.xAdvance,
                DoubleNear(isVertical(mode) ? 82 : 69, 1e-5));
    EXPECT_THAT(isVertical(mode) ? b.yPosition - b.verticalOriginOffset : b.xPosition,
                DoubleNear(isVertical(mode) ? 160 : 143, 1e-5));
  }
}

namespace {

TEST(TextEngineTest, RtlPreservedNewlineKeepsHebrewLinesInSourceOrder) {
  DONNER_SKIP_UNLESS_FULL_TEXT_BUILT_IN();
  Registry registry;
  FontManager fonts(registry);
  const FontHandle font = LoadResvgFont(fonts, "MPLUS1p-Regular.ttf", "Mplus Hebrew");
  ASSERT_THAT(static_cast<bool>(font), testing::IsTrue());
  TextEngine engine(fonts, registry, std::make_unique<TextBackendFull>(fonts, registry));
  components::ComputedTextComponent text;
  auto span = MakeSpan("\xD7\x90\xD7\x91\n\xD7\x92\xD7\x93");
  span.whiteSpace = WhiteSpace::Pre;
  text.spans.push_back(span);
  auto params = MakeTextParams(20);
  params.fontFamilies = {RcString("Mplus Hebrew")};
  const auto runs = engine.layout(text, params);
  ASSERT_THAT(runs, ElementsAre(RunGlyphsAre(SizeIs(5))));
  EXPECT_THAT(runs[0].font, testing::Eq(font));
  EXPECT_THAT(runs[0].glyphs,
              Each(AllOf(GlyphIndexIs(Gt(0)), Field(&TextGlyph::font, FontHandle()))));
  std::vector<uint32_t> clusters;
  for (const auto& glyph : runs[0].glyphs) {
    clusters.push_back(glyph.cluster);
  }
  EXPECT_THAT(clusters, ElementsAre(2u, 0u, 4u, 7u, 5u));
  EXPECT_THAT(runs[0].glyphs[0].yPosition, DoubleNear(0, 1e-5));
  // Pinned Mplus hhea: (1075 + 320 + 90) / 1000 em.
  EXPECT_THAT(runs[0].glyphs[3].yPosition, DoubleNear(29.7, 1e-5));
}

TEST(TextEngineTest, RtlPreservedNewlineKeepsArabicFallbackLinesInSourceOrder) {
  DONNER_SKIP_UNLESS_FULL_TEXT_BUILT_IN();
  Registry registry;
  FontManager fonts(registry);
  const FontHandle primary = LoadResvgFont(fonts, "NotoSans-Regular.ttf", "Latin primary");
  const FontHandle fallback = LoadResvgFont(fonts, "Amiri-Regular.ttf", "Arabic fallback");
  ASSERT_THAT(static_cast<bool>(primary), testing::IsTrue());
  ASSERT_THAT(static_cast<bool>(fallback), testing::IsTrue());
  TextEngine engine(fonts, registry, std::make_unique<TextBackendFull>(fonts, registry));
  components::ComputedTextComponent text;
  auto span = MakeSpan("\xD8\xA8\xD8\xA8\n\xD8\xAA\xD8\xAA");
  span.whiteSpace = WhiteSpace::Pre;
  span.setFontFamilies({RcString("Latin primary"), RcString("Arabic fallback")});
  text.spans.push_back(span);
  auto params = MakeTextParams(20);
  params.fontFamilies = *span.fontFamilies;
  const auto runs = engine.layout(text, params);
  ASSERT_THAT(runs, ElementsAre(RunGlyphsAre(SizeIs(5))));
  EXPECT_THAT(runs[0].font, testing::Eq(primary));
  EXPECT_THAT(runs[0].glyphs[0].font, testing::Eq(fallback));
  EXPECT_THAT(runs[0].glyphs[3].font, testing::Eq(fallback));
  std::vector<uint32_t> clusters;
  for (const auto& glyph : runs[0].glyphs) {
    EXPECT_THAT(glyph.glyphIndex, Gt(0));
    clusters.push_back(glyph.cluster);
  }
  EXPECT_THAT(clusters, ElementsAre(2u, 0u, 4u, 7u, 5u));
  // Root Noto hhea owns the line height: (1069 + 293) / 1000 em.
  EXPECT_THAT(runs[0].glyphs[3].yPosition - runs[0].glyphs[0].yPosition, DoubleNear(27.24, 1e-5));
}

TEST(TextEngineTest, FirstLinePseudoStyleTrimsToFirstWrappedLineWithInlineSize) {
  ParseWarningSink warnings;
  auto parsed = parser::SVGParser::ParseSVG(
      R"(
      <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 400 200">
        <style>
          text::first-line { fill: red; }
        </style>
        <text id="t" font-size="20" style="inline-size: 45px">aaa bbb ccc</text>
      </svg>
      )",
      warnings);
  ASSERT_TRUE(parsed.hasResult());
  SVGDocument document = std::move(parsed.result());
  Registry& registry = document.registry();

  const auto textElement = document.querySelector("#t");
  ASSERT_TRUE(textElement.has_value());
  const EntityHandle rootHandle = textElement->entityHandle();

  FontManager fontManager(registry);
  TextEngine engine = MakeScriptedEngine(registry, fontManager);
  engine.prepareForElement(rootHandle, warnings);
  auto& text = registry.get<components::ComputedTextComponent>(rootHandle.entity());
  engine.resolvePerSpanLayoutStyles(rootHandle, text);

  ASSERT_THAT(text.spans, SizeIs(2));
  EXPECT_EQ(std::string_view(text.spans[0].text), "aaa ");
  EXPECT_EQ(std::string_view(text.spans[1].text), "bbb ccc");
  ASSERT_THAT(text.spans[0].pseudoStyle, testing::NotNull());
  EXPECT_THAT(
      text.spans[0].pseudoStyle->fill.get(),
      testing::Optional(PaintServer(PaintServer::Solid(css::Color(css::RGBA(255, 0, 0, 255))))));
  EXPECT_THAT(text.spans[1].pseudoStyle, testing::IsNull());

  TextLayoutParams params = MakeTextParams(20.0);
  params.inlineSizePx = 45.0;
  const auto runs = engine.layout(text, params);
  ASSERT_THAT(runs, SizeIs(2));
  EXPECT_THAT(DistinctBaselines(runs), SizeIs(3));
}

TEST(TextEngineTest, FirstLineLargerFontSizePreservesWrapBoundaryAfterTrim) {
  ParseWarningSink warnings;
  auto parsed = parser::SVGParser::ParseSVG(
      R"(
      <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 400 200">
        <style>
          text { font-size: 12px; }
          text::first-line { font-size: 24px; fill: red; }
        </style>
        <text id="t" style="inline-size: 75px">aaa bbb ccc</text>
      </svg>
      )",
      warnings);
  ASSERT_TRUE(parsed.hasResult());
  SVGDocument document = std::move(parsed.result());
  Registry& registry = document.registry();

  const auto textElement = document.querySelector("#t");
  ASSERT_TRUE(textElement.has_value());
  const EntityHandle rootHandle = textElement->entityHandle();

  FontManager fontManager(registry);
  TextEngine engine = MakeScriptedEngine(registry, fontManager);
  engine.prepareForElement(rootHandle, warnings);
  auto& text = registry.get<components::ComputedTextComponent>(rootHandle.entity());
  engine.resolvePerSpanLayoutStyles(rootHandle, text);

  ASSERT_THAT(text.spans, SizeIs(2));
  EXPECT_EQ(std::string_view(text.spans[0].text), "aaa ");
  EXPECT_EQ(std::string_view(text.spans[1].text), "bbb ccc");
  EXPECT_THAT(text.spans[0].pseudoStyle, testing::NotNull());
  EXPECT_THAT(text.spans[1].pseudoStyle, testing::IsNull());
  EXPECT_TRUE(text.spans[1].forceWrapBreakBefore);

  TextLayoutParams params = MakeTextParams(12.0);
  params.inlineSizePx = 75.0;
  const auto runs = engine.layout(text, params);
  ASSERT_THAT(runs, SizeIs(2));
  ASSERT_THAT(runs[0].glyphs, Not(IsEmpty()));
  ASSERT_THAT(runs[1].glyphs, Not(IsEmpty()));
  // Even though "bbb" at 12px (18px) would fit beside "aaa " at 24px (48px) within 75px, the
  // trimmed second span must stay on the next line so line 0 never has unstyled trailing words.
  EXPECT_GT(runs[1].glyphs.front().yPosition, runs[0].glyphs.front().yPosition);
}

TEST(TextEngineTest, FirstLetterRelativeFontSizeUsesInheritedFontSizeInLayout) {
  ParseWarningSink warnings;
  auto parsed = parser::SVGParser::ParseSVG(
      R"(
      <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 1000 1000">
        <style>
          text { font-size: 12px; }
          text::first-letter { font-size: 200%; }
        </style>
        <text id="t">Abc</text>
      </svg>
      )",
      warnings);
  ASSERT_TRUE(parsed.hasResult());
  SVGDocument document = std::move(parsed.result());
  Registry& registry = document.registry();

  const auto textElement = document.querySelector("#t");
  ASSERT_TRUE(textElement.has_value());
  const EntityHandle rootHandle = textElement->entityHandle();

  FontManager fontManager(registry);
  TextEngine engine = MakeScriptedEngine(registry, fontManager);
  engine.prepareForElement(rootHandle, warnings);
  auto& text = registry.get<components::ComputedTextComponent>(rootHandle.entity());
  engine.resolvePerSpanLayoutStyles(rootHandle, text);

  ASSERT_THAT(text.spans, SizeIs(2));
  EXPECT_THAT(text.spans[0].fontSize, Eq(Lengthd(24.0, Lengthd::Unit::Px)));
  ASSERT_THAT(text.spans[0].fontMetrics, testing::NotNull());
  EXPECT_DOUBLE_EQ(text.spans[0].fontMetrics->fontSize, 24.0);
  EXPECT_THAT(text.spans[1].fontSize, Eq(Lengthd(12.0, Lengthd::Unit::Px)));

  TextLayoutParams params = MakeTextParams(12.0);
  params.viewBox = Box2d::FromXYWH(0, 0, 1000, 1000);
  const auto runs = engine.layout(text, params);
  ASSERT_THAT(runs, SizeIs(2));
  EXPECT_FLOAT_EQ(runs[0].usedFontSizePx, 24.0f);
  EXPECT_FLOAT_EQ(runs[1].usedFontSizePx, 12.0f);
}

TEST(TextEngineTest, FirstLinePseudoLineHeightShiftsSubsequentLines) {
  ParseWarningSink warnings;
  auto parsed = parser::SVGParser::ParseSVG(
      R"(
      <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
        <style>
          text { font-size: 12px; white-space: pre; }
          text::first-line { line-height: 48px; }
        </style>
        <text id="t">Line1
Line2
Line3</text>
      </svg>
      )",
      warnings);
  ASSERT_TRUE(parsed.hasResult());
  SVGDocument document = std::move(parsed.result());
  Registry& registry = document.registry();

  const auto textElement = document.querySelector("#t");
  ASSERT_THAT(textElement, testing::Optional(testing::_));
  const EntityHandle rootHandle = textElement->entityHandle();

  FontManager fontManager(registry);
  TextEngine engine = MakeScriptedEngine(registry, fontManager);
  engine.prepareForElement(rootHandle, warnings);
  auto& text = registry.get<components::ComputedTextComponent>(rootHandle.entity());
  engine.resolvePerSpanLayoutStyles(rootHandle, text);

  ASSERT_THAT(text.spans, SizeIs(2));
  EXPECT_THAT(text.spans[0].pseudoLineHeightPx, testing::Optional(testing::DoubleNear(48.0, 1e-6)));
  EXPECT_THAT(text.spans[1].pseudoLineHeightPx, Eq(std::nullopt));

  TextLayoutParams params = MakeTextParams(12.0);
  const auto runs = engine.layout(text, params);
  ASSERT_THAT(runs, SizeIs(2));
  ASSERT_THAT(runs[0].glyphs, Not(IsEmpty()));
  ASSERT_GE(runs[1].glyphs.size(), 10u);

  const double line0Y = runs[0].glyphs.front().yPosition;
  // Find first glyph on line 1 ("Line2") and line 2 ("Line3") in runs[1].
  double line1Y = line0Y;
  double line2Y = line0Y;
  for (const auto& glyph : runs[1].glyphs) {
    if (glyph.yPosition > line0Y + 1.0 && line1Y == line0Y) {
      line1Y = glyph.yPosition;
    } else if (glyph.yPosition > line1Y + 1.0 && line1Y != line0Y) {
      line2Y = glyph.yPosition;
      break;
    }
  }
  EXPECT_NEAR(line1Y - line0Y, 48.0, 1e-3);
  EXPECT_GT(line2Y - line1Y, 10.0);
  EXPECT_LT(line2Y - line1Y, 20.0);
}

TEST(TextEngineTest, FirstLineLargerFontSizeExpandsFirstLineHeight) {
  ParseWarningSink warnings;
  auto parsed = parser::SVGParser::ParseSVG(
      R"(
      <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
        <style>
          text { font-size: 12px; inline-size: 75px; }
          text::first-line { font-size: 36px; }
        </style>
        <text id="t">aaa bbb</text>
      </svg>
      )",
      warnings);
  ASSERT_TRUE(parsed.hasResult());
  SVGDocument document = std::move(parsed.result());
  Registry& registry = document.registry();

  const auto textElement = document.querySelector("#t");
  ASSERT_THAT(textElement, testing::Optional(testing::_));
  const EntityHandle rootHandle = textElement->entityHandle();

  FontManager fontManager(registry);
  TextEngine engine = MakeScriptedEngine(registry, fontManager);
  engine.prepareForElement(rootHandle, warnings);
  auto& text = registry.get<components::ComputedTextComponent>(rootHandle.entity());
  engine.resolvePerSpanLayoutStyles(rootHandle, text);

  TextLayoutParams params = MakeTextParams(12.0);
  params.inlineSizePx = 75.0;
  const auto runs = engine.layout(text, params);
  ASSERT_THAT(runs, SizeIs(2));
  ASSERT_THAT(runs[0].glyphs, Not(IsEmpty()));
  ASSERT_THAT(runs[1].glyphs, Not(IsEmpty()));
  EXPECT_NEAR(runs[1].glyphs.front().yPosition - runs[0].glyphs.front().yPosition, 36.0, 1e-3);
}

TEST(TextEngineTest, FirstLetterDistinctFontFamilyMeasuresPseudoFaceForChUnit) {
  ParseWarningSink warnings;
  auto parsed = parser::SVGParser::ParseSVG(
      R"(
      <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 100">
        <style>
          text { font-family: NarrowFace; font-size: 20px; }
          text::first-letter { font-family: WideFace; letter-spacing: 1ch; }
        </style>
        <text id="t">Abc</text>
      </svg>
      )",
      warnings);
  ASSERT_TRUE(parsed.hasResult());
  SVGDocument document = std::move(parsed.result());
  Registry& registry = document.registry();

  auto& fontManager = registry.ctx().emplace<FontManager>(registry);
  fontManager.addFontFace(LoadResvgFontFace("NotoSans-Regular.ttf", "NarrowFace"));
  fontManager.addFontFace(LoadResvgFontFace("NotoSans-Bold.ttf", "WideFace"));
  const FontHandle narrowFont = fontManager.findFont(RcString("NarrowFace"));
  const FontHandle wideFont = fontManager.findFont(RcString("WideFace"));
  ASSERT_TRUE(narrowFont);
  ASSERT_TRUE(wideFont);

  class PerFaceZeroAdvanceBackend final : public ScriptedTextBackend {
  public:
    FontHandle narrowFont;
    FontHandle wideFont;

    ShapedRun shapeRun(FontHandle font, float sizePx, std::string_view text, size_t start,
                       size_t length, bool isVertical, FontVariant variant,
                       bool forceLogicalOrder) const override {
      ShapedRun run = ScriptedTextBackend::shapeRun(font, sizePx, text, start, length, isVertical,
                                                    variant, forceLogicalOrder);
      if (text.substr(start, length) == "0" && run.glyphs.size() == 1) {
        if (font == narrowFont) {
          run.glyphs[0].xAdvance = static_cast<double>(sizePx) * 0.4;
        } else if (font == wideFont) {
          run.glyphs[0].xAdvance = static_cast<double>(sizePx) * 0.9;
        }
      }
      return run;
    }
  };

  auto backend = std::make_unique<PerFaceZeroAdvanceBackend>();
  backend->narrowFont = narrowFont;
  backend->wideFont = wideFont;
  auto& engine = registry.ctx().emplace<TextEngine>(fontManager, registry, std::move(backend));
  TextEngine::installFontMetricsProvider(registry, engine);

  const auto textElement = document.querySelector("#t");
  ASSERT_THAT(textElement, testing::Optional(testing::_));
  const EntityHandle rootHandle = textElement->entityHandle();
  engine.prepareForElement(rootHandle, warnings);
  auto& text = registry.get<components::ComputedTextComponent>(rootHandle.entity());
  engine.resolvePerSpanLayoutStyles(rootHandle, text);

  ASSERT_THAT(text.spans, SizeIs(2));
  ASSERT_THAT(text.spans[0].pseudoStyle, testing::NotNull());
  EXPECT_THAT(text.spans[0].pseudoStyle->letterSpacing.get(),
              testing::Optional(AllOf(Field(&Lengthd::unit, Lengthd::Unit::Px),
                                      Field(&Lengthd::value, DoubleNear(18.0, 1e-6)))));
  EXPECT_NEAR(text.spans[0].letterSpacingPx, 18.0, 1e-6);
}

TEST(TextEngineTest, FirstLetterFontSizeDoesNotAlterOriginatingPositionAttributes) {
  ParseWarningSink warnings;
  auto parsed = parser::SVGParser::ParseSVG(
      R"(
      <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 100">
        <style>
          text { font-size: 20px; }
          text::first-letter { font-size: 40px; }
        </style>
        <text id="t" x="1em">Abc</text>
      </svg>
      )",
      warnings);
  ASSERT_TRUE(parsed.hasResult());
  SVGDocument document = std::move(parsed.result());
  Registry& registry = document.registry();

  const auto textElement = document.querySelector("#t");
  ASSERT_THAT(textElement, testing::Optional(testing::_));
  const EntityHandle rootHandle = textElement->entityHandle();

  FontManager fontManager(registry);
  TextEngine engine = MakeScriptedEngine(registry, fontManager);
  engine.prepareForElement(rootHandle, warnings);
  auto& text = registry.get<components::ComputedTextComponent>(rootHandle.entity());
  engine.resolvePerSpanLayoutStyles(rootHandle, text);

  ASSERT_THAT(text.spans, SizeIs(2));
  EXPECT_THAT(text.spans[0].fontSize, Eq(Lengthd(40.0, Lengthd::Unit::Px)));

  TextLayoutParams params = MakeTextParams(20.0);
  const auto runs = engine.layout(text, params);
  ASSERT_THAT(runs, SizeIs(2));
  ASSERT_THAT(runs[0].glyphs, Not(IsEmpty()));
  EXPECT_DOUBLE_EQ(runs[0].glyphs.front().xPosition, 20.0);
}

TEST(TextEngineTest, FirstLinePseudoStyleTrimsWithCalcInlineSize) {
  ParseWarningSink warnings;
  auto parsed = parser::SVGParser::ParseSVG(
      R"(
      <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 100">
        <style>
          text { font-size: 12px; inline-size: calc(40px + 5px); }
          text::first-line { fill: red; }
        </style>
        <text id="t">aaa bbb ccc</text>
      </svg>
      )",
      warnings);
  ASSERT_TRUE(parsed.hasResult());
  SVGDocument document = std::move(parsed.result());
  Registry& registry = document.registry();

  const auto textElement = document.querySelector("#t");
  ASSERT_THAT(textElement, testing::Optional(testing::_));
  const EntityHandle rootHandle = textElement->entityHandle();

  FontManager fontManager(registry);
  TextEngine engine = MakeScriptedEngine(registry, fontManager);
  engine.prepareForElement(rootHandle, warnings);
  auto& text = registry.get<components::ComputedTextComponent>(rootHandle.entity());
  EXPECT_TRUE(text.needsWrappedFirstLineTrim);
  engine.resolvePerSpanLayoutStyles(rootHandle, text);

  ASSERT_THAT(text.spans, SizeIs(2));
  EXPECT_EQ(std::string_view(text.spans[0].text), "aaa ");
  EXPECT_EQ(std::string_view(text.spans[1].text), "bbb ccc");
  ASSERT_THAT(text.spans[0].pseudoStyle, testing::NotNull());
  EXPECT_THAT(
      text.spans[0].pseudoStyle->fill.get(),
      testing::Optional(PaintServer(PaintServer::Solid(css::Color(css::RGBA(255, 0, 0, 255))))));
  EXPECT_THAT(text.spans[1].pseudoStyle, testing::IsNull());
}

}  // namespace

}  // namespace donner::svg
