#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <iterator>
#include <limits>
#include <memory>
#include <ostream>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "donner/base/Box.h"
#include "donner/base/DomError.h"
#include "donner/base/Expected.h"
#include "donner/base/ParseWarningSink.h"
#include "donner/base/tests/Runfiles.h"
#include "donner/css/FontFace.h"
#include "donner/editor/tests/BitmapGoldenCompare.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/SVGTextElement.h"
#include "donner/svg/parser/SVGParser.h"
#include "donner/svg/renderer/RendererDriver.h"
#include "donner/svg/renderer/tests/RendererTestBackend.h"
#include "donner/svg/resources/FontManager.h"
#include "donner/svg/text/TextEngine.h"
#include "donner/svg/text/TextTier.h"
#include "donner/svg/text/tests/SfntTableTestUtils.h"

namespace donner::svg {
namespace {

constexpr std::string_view kSbixFont =
    "third_party/resvg-test-suite/fonts/case-scoped/text/color-font/sbix/"
    "CFF-and-SBIX.otf";

std::vector<std::uint8_t> LoadFont() {
  std::ifstream input(Runfiles::instance().Rlocation(std::string(kSbixFont)), std::ios::binary);
  return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

using tests::SvgGlyphTable;
using tests::WithSfntTable;

std::vector<std::uint8_t> HideSfntTable(std::vector<std::uint8_t> bytes, std::string_view tag) {
  if (bytes.size() < 12u || tag.size() != 4u) {
    ADD_FAILURE() << "Invalid font or table tag";
    return {};
  }
  const std::size_t count = (static_cast<std::size_t>(bytes[4]) << 8u) | bytes[5];
  if (count > (bytes.size() - 12u) / 16u) {
    ADD_FAILURE() << "Invalid SFNT table directory";
    return {};
  }
  for (std::size_t index = 0; index < count; ++index) {
    const std::size_t record = 12u + index * 16u;
    if (std::equal(tag.begin(), tag.end(), bytes.begin() + record)) {
      bytes[record + 3u] = bytes[record + 3u] == 'x' ? 'w' : 'x';
      return bytes;
    }
  }
  ADD_FAILURE() << "Font does not contain table " << tag;
  return {};
}

bool CorruptHighestResolutionPngPayload(std::vector<std::uint8_t>& bytes) {
  constexpr std::array<std::uint8_t, 4> kIdat = {'I', 'D', 'A', 'T'};
  const auto idat = std::find_end(bytes.begin(), bytes.end(), kIdat.begin(), kIdat.end());
  if (idat == bytes.end() || bytes.end() - idat <= static_cast<std::ptrdiff_t>(kIdat.size())) {
    return false;
  }
  *(idat + static_cast<std::ptrdiff_t>(kIdat.size())) ^= 0xffu;
  return true;
}

void AddFontFace(FontManager& manager, std::vector<std::uint8_t> bytes, bool trusted = true) {
  css::FontFaceSource fontSource;
  fontSource.kind = css::FontFaceSource::Kind::Data;
  fontSource.payload = std::make_shared<const std::vector<std::uint8_t>>(std::move(bytes));
  fontSource.trusted = trusted;
  css::FontFace face;
  face.familyName = RcString("Bitmap");
  face.sources.push_back(std::move(fontSource));
  manager.addFontFace(face);
}

struct GlyphProbe {
  int glyphIndex = 0;
  double xPosition = 0.0;
  double xAdvance = 0.0;

  bool operator==(const GlyphProbe&) const = default;

  friend void PrintTo(const GlyphProbe& glyph, std::ostream* stream) {
    *stream << "{glyph=" << glyph.glyphIndex << ", x=" << glyph.xPosition
            << ", advance=" << glyph.xAdvance << "}";
  }
};

std::vector<Box2d> PathBounds(const std::vector<Path>& paths) {
  std::vector<Box2d> result;
  result.reserve(paths.size());
  for (const Path& path : paths) {
    result.push_back(path.bounds());
  }
  return result;
}

std::vector<Box2d> OutlineBounds(const std::vector<TextGlyphOutline>& outlines) {
  std::vector<Box2d> result;
  result.reserve(outlines.size());
  for (const TextGlyphOutline& outline : outlines) {
    result.push_back(outline.path.bounds());
  }
  return result;
}

struct SceneRender {
  RendererBitmap bitmap;
  RendererResourceStats stats;
  std::vector<std::vector<GlyphProbe>> runs;
  Box2d preAdmissionInkBounds;
  std::optional<Box2d> preAdmissionExtent;
  std::vector<Box2d> preAdmissionPathConversionBounds;
  std::vector<Box2d> preAdmissionOutlineConversionBounds;
  std::optional<Box2d> finalExtent;
  std::vector<Box2d> finalPathConversionBounds;
  std::vector<Box2d> finalOutlineConversionBounds;
  std::vector<Box2d> preAdmissionGlyphPathBounds;
  Box2d inkBounds;
  std::vector<Box2d> glyphPathBounds;
  bool bitmapMetricsAvailable = false;
  bool bitmapDecoded = false;
  bool scalableOutlineAvailable = false;
};

/// The cell of the first character of \p text, or \c std::nullopt if \p text is empty, as in the
/// blank reference scenes.
std::optional<Box2d> FirstCharacterExtent(const SVGTextElement& text) {
  const Expected<Box2d, DomError> extent = text.getExtentOfChar(0);
  return extent.has_value() ? std::optional<Box2d>(*extent) : std::nullopt;
}

SceneRender RenderScene(std::string_view body, bool includeSbix = true,
                        std::string_view selector = {}, bool corruptSbixPng = false,
                        std::string_view svgGlyph = {}, bool trustedFont = true,
                        bool captureConversions = false) {
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  const std::string source =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="96" height="96")svg"
      R"svg( font-size="62.5" font-family="Bitmap">)svg" +
      std::string(body) + "</svg>";
  auto parsed = parser::SVGParser::ParseSVG(source, warnings);
  if (parsed.hasError()) {
    ADD_FAILURE() << "Could not parse sbix paint-order scene: " << parsed.error().reason;
    return {};
  }
  SVGDocument document = std::move(parsed.result());
  Registry& registry = document.registry();
  auto& manager = registry.ctx().contains<FontManager>()
                      ? registry.ctx().get<FontManager>()
                      : registry.ctx().emplace<FontManager>(registry);
  std::vector<std::uint8_t> bytes = LoadFont();
  if (!includeSbix) {
    bytes = HideSfntTable(std::move(bytes), "sbix");
  } else if (corruptSbixPng && !CorruptHighestResolutionPngPayload(bytes)) {
    ADD_FAILURE() << "Could not locate the sbix PNG payload";
    return {};
  }
  if (!svgGlyph.empty()) {
    bytes = WithSfntTable(bytes, "SVG ", SvgGlyphTable(/*glyphIndex=*/2u, svgGlyph));
  }
  AddFontFace(manager, std::move(bytes), trustedFont);

  SceneRender result;
  std::optional<SVGElement> selected;
  if (!selector.empty()) {
    selected = document.querySelector(selector);
    EXPECT_THAT(selected, testing::Optional(testing::_)) << selector;
    if (!selected) {
      return result;
    }
    const SVGTextElement text = selected->cast<SVGTextElement>();
    result.preAdmissionInkBounds = text.inkBoundingBox();
    result.preAdmissionExtent = FirstCharacterExtent(text);
    if (captureConversions) {
      result.preAdmissionPathConversionBounds = PathBounds(text.convertToPath());
      result.preAdmissionOutlineConversionBounds = OutlineBounds(text.convertToOutlineGlyphs());
    }
    TextEngine& engine = registry.ctx().get<TextEngine>();
    for (const Path& path : engine.computedGlyphPaths(selected->entityHandle())) {
      result.preAdmissionGlyphPathBounds.push_back(path.bounds());
    }
  }

  std::unique_ptr<RendererInterface> renderer = CreateActiveRendererInstance();
  if (!renderer) {
    ADD_FAILURE() << "Active renderer is unavailable";
    return {};
  }
  RendererDriver(*renderer).draw(document);
  result.stats = renderer->resourceStats();
  result.bitmap = SnapshotActiveFrame(*renderer);
  if (selector.empty()) {
    return result;
  }
  result.finalExtent = FirstCharacterExtent(selected->cast<SVGTextElement>());
  if (captureConversions) {
    result.finalPathConversionBounds = PathBounds(selected->cast<SVGTextElement>().convertToPath());
    result.finalOutlineConversionBounds =
        OutlineBounds(selected->cast<SVGTextElement>().convertToOutlineGlyphs());
  }
  auto access = document.writeAccess();
  TextEngine& engine = registry.ctx().get<TextEngine>();
  const auto& geometry = engine.ensureComputedTextGeometryComponent(selected->entityHandle());
  result.inkBounds = engine.computedInkBounds(selected->entityHandle());
  for (const Path& path : engine.computedGlyphPaths(selected->entityHandle())) {
    result.glyphPathBounds.push_back(path.bounds());
  }
  for (const TextRun& run : geometry.runs) {
    if (run.glyphs.empty()) {
      continue;
    }
    std::vector<GlyphProbe>& glyphs = result.runs.emplace_back();
    for (const TextGlyph& glyph : run.glyphs) {
      glyphs.push_back({glyph.glyphIndex, glyph.xPosition, glyph.xAdvance});
    }
    if (!result.bitmapMetricsAvailable && !result.bitmapDecoded &&
        !result.scalableOutlineAvailable) {
      const TextGlyph& glyph = run.glyphs.front();
      const FontHandle font = GlyphFont(run, glyph);
      const float scale =
          engine.scaleForPixelHeight(font, run.usedFontSizePx) * glyph.fontSizeScale;
      const auto metrics = engine.bitmapGlyphMetrics(font, glyph.glyphIndex, scale);
      result.bitmapMetricsAvailable = metrics.has_value();
      result.bitmapDecoded = metrics && engine.bitmapGlyphDecodeResult(*metrics) ==
                                            TextEngine::BitmapGlyphDecodeResult::Decoded;
      result.scalableOutlineAvailable = !engine.glyphOutline(font, glyph.glyphIndex, scale).empty();
    }
  }
  return result;
}

void ExpectOutlineFallbackMatches(const SceneRender& actual, const SceneRender& reference,
                                  std::string_view label) {
  SCOPED_TRACE(label);
  ASSERT_THAT(reference.preAdmissionPathConversionBounds, testing::SizeIs(1u));
  ASSERT_THAT(reference.preAdmissionOutlineConversionBounds, testing::SizeIs(1u));
  ASSERT_THAT(reference.finalPathConversionBounds, testing::SizeIs(1u));
  ASSERT_THAT(reference.finalOutlineConversionBounds, testing::SizeIs(1u));
  EXPECT_THAT(actual.runs, testing::Eq(reference.runs));
  EXPECT_THAT(actual.preAdmissionInkBounds, testing::Eq(reference.preAdmissionInkBounds));
  EXPECT_THAT(actual.preAdmissionExtent, testing::Eq(reference.preAdmissionExtent));
  EXPECT_THAT(actual.preAdmissionPathConversionBounds,
              testing::Eq(reference.preAdmissionPathConversionBounds));
  EXPECT_THAT(actual.preAdmissionOutlineConversionBounds,
              testing::Eq(reference.preAdmissionOutlineConversionBounds));
  EXPECT_THAT(actual.inkBounds, testing::Eq(reference.inkBounds));
  EXPECT_THAT(actual.finalExtent, testing::Eq(reference.finalExtent));
  EXPECT_THAT(actual.preAdmissionInkBounds, testing::Eq(actual.inkBounds));
  EXPECT_THAT(actual.preAdmissionExtent, testing::Eq(actual.finalExtent));
  EXPECT_THAT(actual.finalPathConversionBounds, testing::Eq(reference.finalPathConversionBounds));
  EXPECT_THAT(actual.finalOutlineConversionBounds,
              testing::Eq(reference.finalOutlineConversionBounds));
  EXPECT_THAT(actual.preAdmissionPathConversionBounds,
              testing::Eq(actual.finalPathConversionBounds));
  EXPECT_THAT(actual.preAdmissionOutlineConversionBounds,
              testing::Eq(actual.finalOutlineConversionBounds));
  EXPECT_THAT(actual.glyphPathBounds, testing::Eq(reference.glyphPathBounds));
  editor::tests::CompareBitmapToBitmap(actual.bitmap, reference.bitmap, std::string(label),
                                       editor::tests::PixelmatchIdentityParams());
}

TEST(BitmapGlyphPaintOrderTest, ScalableSbixGeometryIsStableAcrossFirstDraw) {
  const SceneRender actual =
      RenderScene(R"(<text id="probe" x="16" y="80">A</text>)", true, "#probe");
  ASSERT_THAT(actual.bitmapDecoded, testing::IsTrue());
  ASSERT_THAT(actual.scalableOutlineAvailable, testing::IsTrue());
  // The 512 strike covers one em, scaled to 62.5 user units with its bottom at y=80.
  EXPECT_THAT(actual.inkBounds, testing::Eq(Box2d::FromXYWH(16, 17.5, 62.5, 62.5)));
  EXPECT_THAT(actual.preAdmissionInkBounds, testing::Eq(actual.inkBounds));
  EXPECT_THAT(actual.preAdmissionExtent, testing::Eq(actual.finalExtent));
  EXPECT_THAT(actual.preAdmissionGlyphPathBounds, testing::IsEmpty());
  EXPECT_THAT(actual.glyphPathBounds, testing::IsEmpty());
}

TEST(BitmapGlyphPaintOrderTest, SyntheticSmallCapsUseTheReducedBitmapStrikeAndExtent) {
  // The font has no native small caps. Its synthesized "a" should paint like a 50 px capital
  // (80% of 62.5 px) and occupy the same ink box before and after renderer admission.
  const SceneRender small = RenderScene(
      R"(<text id="probe" x="16" y="80" font-variant="small-caps">a</text>)", true, "#probe");
  const SceneRender reference =
      RenderScene(R"(<text id="probe" x="16" y="80" font-size="50">A</text>)", true, "#probe");
  ASSERT_THAT(reference.bitmapDecoded, testing::IsTrue());
  EXPECT_THAT(small.bitmapDecoded, testing::IsTrue());
  EXPECT_THAT(small.preAdmissionInkBounds, testing::Eq(reference.preAdmissionInkBounds));
  EXPECT_THAT(small.preAdmissionExtent, testing::Eq(reference.preAdmissionExtent));
  EXPECT_THAT(small.finalExtent, testing::Eq(reference.finalExtent));
  EXPECT_THAT(small.inkBounds, testing::Eq(reference.inkBounds));
  editor::tests::CompareBitmapToBitmap(small.bitmap, reference.bitmap,
                                       "synthetic_small_cap_sbix_scale",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST(BitmapGlyphPaintOrderTest, UnrenderableSbixPngFallsBackToScalableOutline) {
  constexpr std::string_view kScene = R"(<text id="probe" x="16" y="80">A</text>)";
  constexpr std::string_view kBlank = R"(<text id="probe" x="16" y="80"></text>)";
  const SceneRender actual =
      RenderScene(kScene, /*includeSbix=*/true, "#probe", /*corruptSbixPng=*/true);
  const SceneRender outlineReference = RenderScene(kScene, /*includeSbix=*/false, "#probe");
  const RendererBitmap blank = RenderScene(kBlank, /*includeSbix=*/false).bitmap;

  EXPECT_THAT(actual.bitmapMetricsAvailable, testing::IsTrue());
  EXPECT_THAT(actual.bitmapDecoded, testing::IsFalse());
  EXPECT_THAT(actual.scalableOutlineAvailable, testing::IsTrue());
  EXPECT_THAT(actual.preAdmissionGlyphPathBounds,
              testing::Eq(outlineReference.preAdmissionGlyphPathBounds));
  EXPECT_THAT(actual.preAdmissionInkBounds, testing::Eq(actual.inkBounds));
  EXPECT_THAT(actual.preAdmissionExtent, testing::Eq(actual.finalExtent));
  EXPECT_THAT(actual.finalExtent, testing::Eq(outlineReference.finalExtent));
  EXPECT_THAT(actual.inkBounds, testing::Eq(outlineReference.inkBounds));
  EXPECT_THAT(actual.glyphPathBounds, testing::Eq(outlineReference.glyphPathBounds));
  auto signalParams = editor::tests::PixelmatchIdentityParams();
  signalParams.maxMismatchedPixels = std::numeric_limits<int>::max();
  int outlinePixels = -1;
  editor::tests::CompareBitmapToBitmap(outlineReference.bitmap, blank,
                                       "unrenderable_sbix_outline_signal", signalParams,
                                       &outlinePixels);
  ASSERT_THAT(outlinePixels, testing::Gt(100));
  editor::tests::CompareBitmapToBitmap(actual.bitmap, outlineReference.bitmap,
                                       "unrenderable_sbix_outline_fallback",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST(BitmapGlyphPaintOrderTest, TextClipUsesScalableContoursEvenWhenTheGlyphPaintsABitmap) {
  constexpr std::string_view kSingle = R"svg(
    <defs><clipPath id="cut"><text x="12" y="80">A</text></clipPath></defs>
    <rect width="96" height="96" fill="lime" clip-path="url(#cut)"/>)svg";
  constexpr std::string_view kMixed = R"svg(
    <defs><clipPath id="cut"><text x="4" y="68" font-size="36"
        transform="rotate(-10 48 48)">BA</text></clipPath></defs>
    <rect width="96" height="96" fill="lime" clip-path="url(#cut)"/>)svg";
  constexpr std::string_view kWithoutA = R"svg(
    <defs><clipPath id="cut"><text x="4" y="68" font-size="36"
        transform="rotate(-10 48 48)">B</text></clipPath></defs>
    <rect width="96" height="96" fill="lime" clip-path="url(#cut)"/>)svg";
  const RendererBitmap single = RenderScene(kSingle, /*includeSbix=*/false).bitmap;
  const RendererBitmap mixed = RenderScene(kMixed, /*includeSbix=*/false).bitmap;
  auto measure = editor::tests::PixelmatchIdentityParams();
  measure.maxMismatchedPixels = std::numeric_limits<int>::max();
  int singleInk = -1;
  int addedInk = -1;
  editor::tests::CompareBitmapToBitmap(single, RenderScene("").bitmap, "sbix_single_clip_signal",
                                       measure, &singleInk);
  editor::tests::CompareBitmapToBitmap(mixed, RenderScene(kWithoutA).bitmap,
                                       "sbix_mixed_clip_signal", measure, &addedInk);
  ASSERT_THAT(singleInk, testing::Gt(100));
  ASSERT_THAT(addedInk, testing::Gt(10));
  editor::tests::CompareBitmapToBitmap(RenderScene(kSingle).bitmap, single, "sbix_scalable_clip",
                                       editor::tests::PixelmatchIdentityParams());
  editor::tests::CompareBitmapToBitmap(RenderScene(kMixed).bitmap, mixed, "sbix_mixed_clip",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST(BitmapGlyphPaintOrderTest, UntrustedSvgGlyphDoesNotOverrideOrdinaryFontFallback) {
  constexpr std::string_view kScene = R"(<text id="probe" x="16" y="80">A</text>)";
  constexpr std::string_view kSvgGlyph = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" id="glyph2">
      <rect x="0" y="-1000" width="1000" height="1000" fill="lime"/>
    </svg>)svg";
  const SceneRender trustedOutline =
      RenderScene(kScene, /*includeSbix=*/false, "#probe", /*corruptSbixPng=*/false,
                  /*svgGlyph=*/{}, /*trustedFont=*/true, /*captureConversions=*/true);
  const SceneRender trusted = RenderScene(kScene, /*includeSbix=*/false, "#probe",
                                          /*corruptSbixPng=*/false, kSvgGlyph,
                                          /*trustedFont=*/true);
  const SceneRender untrustedOutline =
      RenderScene(kScene, /*includeSbix=*/false, "#probe", /*corruptSbixPng=*/false,
                  /*svgGlyph=*/{}, /*trustedFont=*/false, /*captureConversions=*/true);
  const SceneRender untrusted = RenderScene(kScene, /*includeSbix=*/false, "#probe",
                                            /*corruptSbixPng=*/false, kSvgGlyph,
                                            /*trustedFont=*/false,
                                            /*captureConversions=*/true);

  ASSERT_THAT(trustedOutline.scalableOutlineAvailable, testing::IsTrue());
  auto signalParams = editor::tests::PixelmatchIdentityParams();
  signalParams.maxMismatchedPixels = std::numeric_limits<int>::max();
  int svgPixels = -1;
  editor::tests::CompareBitmapToBitmap(trusted.bitmap, trustedOutline.bitmap,
                                       "trusted_svg_glyph_signal", signalParams, &svgPixels);
  ASSERT_THAT(svgPixels, testing::Gt(100));
  ExpectOutlineFallbackMatches(untrusted, untrustedOutline, "untrusted_svg_glyph_font_fallback");
  if (!IsFullTextBuiltIn()) {
    return;
  }
  ASSERT_THAT(untrusted.runs, testing::ElementsAre(testing::SizeIs(1u)));
  EXPECT_THAT(untrusted.runs[0][0].glyphIndex, testing::Eq(2));
  EXPECT_THAT(untrusted.scalableOutlineAvailable, testing::IsTrue());
  EXPECT_THAT(untrusted.runs, testing::Eq(trustedOutline.runs));
  EXPECT_THAT(untrusted.glyphPathBounds, testing::Eq(trustedOutline.glyphPathBounds));
  editor::tests::CompareBitmapToBitmap(untrusted.bitmap, trustedOutline.bitmap,
                                       "untrusted_svg_same_face_outline",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST(BitmapGlyphPaintOrderTest, TrustedOutsideEmSvgBoundsAndConversionAreDrawIndependent) {
  constexpr std::string_view kScene = R"(<text id="probe" x="16" y="80">A</text>)";
  constexpr std::string_view kSvgGlyph = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" id="glyph2">
      <rect x="-500" y="-1500" width="2000" height="2000" fill="lime"/>
    </svg>)svg";
  const SceneRender actual = RenderScene(kScene, /*includeSbix=*/false, "#probe",
                                         /*corruptSbixPng=*/false, kSvgGlyph,
                                         /*trustedFont=*/true, /*captureConversions=*/true);
  const Box2d expected = Box2d::FromXYWH(-15.25, -13.75, 125.0, 125.0);

  EXPECT_THAT(actual.preAdmissionInkBounds, testing::Eq(expected));
  EXPECT_THAT(actual.preAdmissionExtent, testing::Eq(expected));
  EXPECT_THAT(actual.preAdmissionPathConversionBounds, testing::IsEmpty());
  EXPECT_THAT(actual.preAdmissionOutlineConversionBounds, testing::IsEmpty());
  EXPECT_THAT(actual.inkBounds, testing::Eq(expected));
  EXPECT_THAT(actual.finalExtent, testing::Eq(expected));
  EXPECT_THAT(actual.finalPathConversionBounds, testing::IsEmpty());
  EXPECT_THAT(actual.finalOutlineConversionBounds, testing::IsEmpty());
}

TEST(BitmapGlyphPaintOrderTest, UnknownSvgBoundsKeepSameFaceOutlineGeometryAndConversion) {
  constexpr std::string_view kScene = R"(<text id="probe" x="16" y="80">A</text>)";
  constexpr std::string_view kSvgGlyph = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" id="glyph2">
      <image x="-1000" y="-2000" width="500" height="500"
             href="data:image/png;base64,iVBORw0KGgoAAAANSUhEUgAAAAIAAAACCAIAAAD91JpzAAAAEElEQVR4nGP4z8AARAwQCgAf7gP9i18U1AAAAABJRU5ErkJggg=="/>
    </svg>)svg";
  const SceneRender outline =
      RenderScene(kScene, /*includeSbix=*/false, "#probe", /*corruptSbixPng=*/false,
                  /*svgGlyph=*/{}, /*trustedFont=*/true, /*captureConversions=*/true);
  const SceneRender actual = RenderScene(kScene, /*includeSbix=*/false, "#probe",
                                         /*corruptSbixPng=*/false, kSvgGlyph,
                                         /*trustedFont=*/true, /*captureConversions=*/true);

  ASSERT_THAT(actual.scalableOutlineAvailable, testing::IsTrue());
  ExpectOutlineFallbackMatches(actual, outline, "unknown_svg_image_outline_fallback");
}

TEST(BitmapGlyphPaintOrderTest, MalformedSvgKeepsSameFaceOutlineGeometryAndConversion) {
  constexpr std::string_view kScene = R"(<text id="probe" x="16" y="80">A</text>)";
  const SceneRender outline =
      RenderScene(kScene, /*includeSbix=*/false, "#probe", /*corruptSbixPng=*/false,
                  /*svgGlyph=*/{}, /*trustedFont=*/true, /*captureConversions=*/true);
  const SceneRender actual = RenderScene(kScene, /*includeSbix=*/false, "#probe",
                                         /*corruptSbixPng=*/false, /*svgGlyph=*/"<svg",
                                         /*trustedFont=*/true, /*captureConversions=*/true);

  ASSERT_THAT(actual.scalableOutlineAvailable, testing::IsTrue());
  ExpectOutlineFallbackMatches(actual, outline, "malformed_svg_outline_fallback");
}

TEST(BitmapGlyphPaintOrderTest, TextClipUsesScalableContoursWhenTheGlyphPaintsAnSvgDocument) {
  constexpr std::string_view kClip = R"svg(
    <defs><clipPath id="cut"><text x="4" y="68" font-size="36"
        transform="rotate(-10 48 48)">BA</text></clipPath></defs>
    <rect width="96" height="96" fill="lime" clip-path="url(#cut)"/>)svg";
  constexpr std::string_view kSvgGlyph = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" id="glyph2">
      <rect x="-500" y="-1500" width="2000" height="2000" fill="red"/>
    </svg>)svg";
  const RendererBitmap outlineClip = RenderScene(kClip, /*includeSbix=*/false).bitmap;
  const RendererBitmap svgGlyphClip =
      RenderScene(kClip, /*includeSbix=*/false, /*selector=*/{}, /*corruptSbixPng=*/false,
                  kSvgGlyph, /*trustedFont=*/true)
          .bitmap;
  auto measure = editor::tests::PixelmatchIdentityParams();
  measure.maxMismatchedPixels = std::numeric_limits<int>::max();
  int clipInk = -1;
  editor::tests::CompareBitmapToBitmap(outlineClip, RenderScene("").bitmap, "svg_glyph_clip_signal",
                                       measure, &clipInk);
  ASSERT_THAT(clipInk, testing::Gt(100));
  // The document's ink reaches far outside the contour; the clip is still the contour.
  editor::tests::CompareBitmapToBitmap(svgGlyphClip, outlineClip, "svg_glyph_scalable_clip",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST(BitmapGlyphPaintOrderTest, SameFaceOutlineAndSbixKeepGlyphOrder) {
  const SceneRender outlineThenBitmap =
      RenderScene(R"(<text id="probe" x="16" y="80" dx="0 -37.5">BA</text>)", true, "#probe");
  const SceneRender bitmapThenOutline =
      RenderScene(R"(<text id="probe" x="16" y="80" dx="0 -59.3125">AB</text>)", true, "#probe");
  const SceneRender outlineBitmapOutline = RenderScene(
      R"(<text id="probe" x="8" y="80" dx="0 -17.5 -39.3125">BAB</text>)", true, "#probe");
  const RendererBitmap outlineThenBitmapReference =
      RenderScene(R"(<text x="16" y="80">B</text><text x="16" y="80">A</text>)").bitmap;
  const RendererBitmap bitmapThenOutlineReference =
      RenderScene(R"(<text x="16" y="80">A</text><text x="16" y="80">B</text>)").bitmap;
  const RendererBitmap outlineBitmapOutlineReference =
      RenderScene(R"(<text x="8" y="80">B</text><text x="28" y="80">A</text>)"
                  R"(<text x="48" y="80">B</text>)")
          .bitmap;
  const RendererBitmap wronglyDeferredOutlineReference =
      RenderScene(R"(<text x="28" y="80">A</text><text x="8" y="80">B</text>)"
                  R"(<text x="48" y="80">B</text>)")
          .bitmap;

  ASSERT_THAT(outlineThenBitmap.runs, testing::SizeIs(1u));
  ASSERT_THAT(outlineThenBitmap.runs[0], testing::SizeIs(2u));
  EXPECT_THAT(outlineThenBitmap.runs[0][0].glyphIndex, testing::Eq(3));
  EXPECT_THAT(outlineThenBitmap.runs[0][1].glyphIndex, testing::Eq(2));
  EXPECT_NEAR(outlineThenBitmap.runs[0][0].xPosition, outlineThenBitmap.runs[0][1].xPosition, 0.01);
  ASSERT_THAT(bitmapThenOutline.runs, testing::SizeIs(1u));
  ASSERT_THAT(bitmapThenOutline.runs[0], testing::SizeIs(2u));
  EXPECT_THAT(bitmapThenOutline.runs[0][0].glyphIndex, testing::Eq(2));
  EXPECT_THAT(bitmapThenOutline.runs[0][1].glyphIndex, testing::Eq(3));
  EXPECT_NEAR(bitmapThenOutline.runs[0][0].xPosition, bitmapThenOutline.runs[0][1].xPosition, 0.01);
  ASSERT_THAT(outlineBitmapOutline.runs, testing::SizeIs(1u));
  ASSERT_THAT(outlineBitmapOutline.runs[0], testing::SizeIs(3u));
  EXPECT_THAT(outlineBitmapOutline.runs[0][0].glyphIndex, testing::Eq(3));
  EXPECT_THAT(outlineBitmapOutline.runs[0][1].glyphIndex, testing::Eq(2));
  EXPECT_THAT(outlineBitmapOutline.runs[0][2].glyphIndex, testing::Eq(3));
  EXPECT_NEAR(outlineBitmapOutline.runs[0][0].xPosition, 8.0, 0.01);
  EXPECT_NEAR(outlineBitmapOutline.runs[0][1].xPosition, 28.0, 0.01);
  EXPECT_NEAR(outlineBitmapOutline.runs[0][2].xPosition, 48.0, 0.01);
  EXPECT_THAT(outlineBitmapOutline.stats.textUniqueOutlines,
              testing::AllOf(testing::Ge(2u), testing::Le(3u)));
  EXPECT_THAT(outlineBitmapOutline.stats.textGlyphOccurrences, testing::Eq(3u));

  auto orderingSignalParams = editor::tests::PixelmatchIdentityParams();
  orderingSignalParams.maxMismatchedPixels = std::numeric_limits<int>::max();
  int orderingSignal = -1;
  editor::tests::CompareBitmapToBitmap(outlineThenBitmapReference, bitmapThenOutlineReference,
                                       "same_face_outline_sbix_order_signal", orderingSignalParams,
                                       &orderingSignal);
  EXPECT_THAT(orderingSignal, testing::Gt(100));
  auto interiorSignalParams = editor::tests::PixelmatchIdentityParams();
  interiorSignalParams.maxMismatchedPixels = std::numeric_limits<int>::max();
  int interiorSignal = -1;
  editor::tests::CompareBitmapToBitmap(
      outlineBitmapOutlineReference, wronglyDeferredOutlineReference,
      "same_face_interior_sbix_order_signal", interiorSignalParams, &interiorSignal);
  EXPECT_THAT(interiorSignal, testing::Gt(100));
  editor::tests::CompareBitmapToBitmap(outlineThenBitmap.bitmap, outlineThenBitmapReference,
                                       "same_face_outline_then_sbix",
                                       editor::tests::PixelmatchIdentityParams());
  editor::tests::CompareBitmapToBitmap(bitmapThenOutline.bitmap, bitmapThenOutlineReference,
                                       "same_face_sbix_then_outline",
                                       editor::tests::PixelmatchIdentityParams());
  editor::tests::CompareBitmapToBitmap(outlineBitmapOutline.bitmap, outlineBitmapOutlineReference,
                                       "same_face_outline_sbix_outline",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST(BitmapGlyphPaintOrderTest, SameFaceBitmapParticipatesInFillPaintOrder) {
  struct Case {
    const char* name;
    const char* paintOrder;
    std::string reference;
  };
  // The two B outlines form a single stroke shape in one text chunk. Keep their original
  // positions (37.5 advance plus 2.5 spacing) when drawing that component independently.
  for (
      const Case& test : {
          Case{
              "fill_stroke", "fill stroke",
              R"(<text x="8" y="80" fill="red">B</text>)"
              R"(<text x="28" y="80">A</text>)"
              R"(<text x="48" y="80" fill="red">B</text>)"
              R"(<text x="8" y="80" dx="0 2.5" fill="none" stroke="blue" stroke-width="4">BB</text>)"},
          Case{
              "stroke_fill", "stroke fill",
              R"(<text x="8" y="80" dx="0 2.5" fill="none" stroke="blue" stroke-width="4">BB</text>)"
              R"(<text x="8" y="80" fill="red">B</text>)"
              R"(<text x="28" y="80">A</text>)"
              R"(<text x="48" y="80" fill="red">B</text>)"},
      }) {
    SCOPED_TRACE(test.name);
    const std::string actual =
        std::string(R"(<text id="probe" x="8" y="80" dx="0 -17.5 -39.3125" fill="red")"
                    R"( stroke="blue" stroke-width="4" paint-order=")") +
        test.paintOrder + R"(">BAB</text>)";
    editor::tests::CompareBitmapToBitmap(
        RenderScene(actual).bitmap, RenderScene(test.reference).bitmap,
        std::string("same_face_") + test.name, editor::tests::PixelmatchIdentityParams());
  }
}

TEST(BitmapGlyphPaintOrderTest, TransformedMixedRunKeepsGradientAndPatternOnItsOutlines) {
  constexpr std::string_view kPaints = R"svg(
    <defs>
      <linearGradient id="gradient" gradientUnits="userSpaceOnUse" x1="8" x2="80">
        <stop stop-color="red"/><stop offset="1" stop-color="blue"/>
      </linearGradient>
      <pattern id="pattern" patternUnits="userSpaceOnUse" width="8" height="8">
        <rect width="8" height="8" fill="navy"/><rect width="4" height="8" fill="lime"/>
      </pattern>
    </defs>)svg";
  for (const std::string name : {"gradient", "pattern"}) {
    SCOPED_TRACE(name);
    const auto render = [&](std::string_view children) {
      return RenderScene(std::string(kPaints) +
                         "<g transform='translate(6 4) scale(.875)' fill='url(#" + name + ")'>" +
                         std::string(children) + "</g>")
          .bitmap;
    };
    const auto expected = render(R"(<text x="8" y="80">B</text><text x="28" y="80">A</text>)"
                                 R"(<text x="48" y="80">B</text>)");
    const auto reversed = render(R"(<text x="28" y="80">A</text><text x="8" y="80">B</text>)"
                                 R"(<text x="48" y="80">B</text>)");
    auto paintSignalParams = editor::tests::PixelmatchIdentityParams();
    paintSignalParams.maxMismatchedPixels = std::numeric_limits<int>::max();
    int paintSignal = -1;
    editor::tests::CompareBitmapToBitmap(expected, reversed, name + "_bitmap_order_signal",
                                         paintSignalParams, &paintSignal);
    ASSERT_THAT(paintSignal, testing::Gt(100));
    const auto actual = render(R"(<text x="8" y="80" dx="0 -17.5 -39.3125">BAB</text>)");
    editor::tests::CompareBitmapToBitmap(actual, expected, name + "_bitmap_order",
                                         editor::tests::PixelmatchIdentityParams());
  }
}

TEST(BitmapGlyphPaintOrderTest, StretchedSpaceAdvancesWithoutAnOutline) {
  constexpr std::string_view kScene = R"(
    <defs><path id="curve" d="M8 76 C24 4 72 4 88 76"/></defs>
    <text id="probe" font-size="32"><textPath href="#curve" method="stretch">B A</textPath></text>
  )";
  constexpr std::string_view kFirstOnly = R"(
    <defs><path id="curve" d="M8 76 C24 4 72 4 88 76"/></defs>
    <text font-size="32"><textPath href="#curve" method="stretch">B</textPath></text>
  )";
  const SceneRender actual = RenderScene(kScene, /*includeSbix=*/true, "#probe");
  ASSERT_THAT(actual.runs, testing::ElementsAre(testing::SizeIs(3u)));
  EXPECT_THAT(actual.runs[0][1].glyphIndex, testing::Eq(1));
  EXPECT_THAT(actual.runs[0][1].xAdvance, testing::Gt(0.0));
  const RendererBitmap expected = RenderScene(kScene, /*includeSbix=*/false).bitmap;
  auto trailingInkParams = editor::tests::PixelmatchIdentityParams();
  trailingInkParams.maxMismatchedPixels = std::numeric_limits<int>::max();
  int trailingInk = -1;
  editor::tests::CompareBitmapToBitmap(expected, RenderScene(kFirstOnly).bitmap, "after_space_ink",
                                       trailingInkParams, &trailingInk);
  ASSERT_THAT(trailingInk, testing::Gt(0));
  editor::tests::CompareBitmapToBitmap(actual.bitmap, expected, "stretched_space",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST(BitmapGlyphPaintOrderTest, StretchedTextPathUsesScalableOutlineInsteadOfSbixStrike) {
  constexpr std::string_view kScene = R"(
    <defs><path id="curve" d="M8 76 C24 4 72 4 88 76"/></defs>
    <text id="probe"><textPath href="#curve" method="stretch">A</textPath></text>
  )";
  constexpr std::string_view kBlank =
      R"(<defs><path id="curve" d="M8 76 C24 4 72 4 88 76"/></defs><text id="probe"/>)";
  const SceneRender outlineReference = RenderScene(kScene, /*includeSbix=*/false, "#probe");
  const SceneRender bitmapFace = RenderScene(kScene, /*includeSbix=*/true, "#probe");
  ASSERT_THAT(outlineReference.runs, testing::ElementsAre(testing::SizeIs(1u)));
  ASSERT_THAT(bitmapFace.runs, testing::ElementsAre(testing::SizeIs(1u)));
  EXPECT_THAT(outlineReference.runs[0][0].glyphIndex, testing::Eq(2));
  EXPECT_THAT(bitmapFace.runs[0][0].glyphIndex, testing::Eq(2));
  EXPECT_NEAR(outlineReference.runs[0][0].xAdvance, bitmapFace.runs[0][0].xAdvance, 1e-6);
  auto outlineInkParams = editor::tests::PixelmatchIdentityParams();
  outlineInkParams.maxMismatchedPixels = std::numeric_limits<int>::max();
  int outlineInk = -1;
  editor::tests::CompareBitmapToBitmap(
      outlineReference.bitmap, RenderScene(kBlank, /*includeSbix=*/false, "#probe").bitmap,
      "stretched_sbix_outline_signal", outlineInkParams, &outlineInk);
  EXPECT_THAT(outlineInk, testing::Gt(100));
  editor::tests::CompareBitmapToBitmap(bitmapFace.bitmap, outlineReference.bitmap,
                                       "stretched_sbix_uses_outline",
                                       editor::tests::PixelmatchIdentityParams());
}

}  // namespace
}  // namespace donner::svg
