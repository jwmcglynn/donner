#include "donner/svg/renderer/OpenTypeSvgGlyphRenderer.h"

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
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include "donner/base/Transform.h"
#include "donner/base/tests/ParseResultTestUtils.h"
#include "donner/base/tests/Runfiles.h"
#include "donner/css/FontFace.h"
#include "donner/editor/tests/BitmapGoldenCompare.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/SVGTextElement.h"
#include "donner/svg/components/ComputedClipPathsComponent.h"
#include "donner/svg/components/RenderingInstanceComponent.h"
#include "donner/svg/components/shadow/ShadowEntityComponent.h"
#include "donner/svg/components/shadow/ShadowTreeSystem.h"
#include "donner/svg/components/style/ComputedStyleComponent.h"
#include "donner/svg/parser/SVGParser.h"
#include "donner/svg/renderer/RenderSnapshot.h"
#include "donner/svg/renderer/Renderer.h"
#include "donner/svg/renderer/RendererDriver.h"
#include "donner/svg/renderer/RendererUtils.h"
#include "donner/svg/renderer/tests/RendererTestBackend.h"
#include "donner/svg/resources/FontManager.h"
#include "donner/svg/text/OpenTypeSvgGlyph.h"
#include "donner/svg/text/tests/SfntTableTestUtils.h"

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

OpenTypeSvgGlyphContextPaint SolidGlyphContext(const css::RGBA& fill) {
  return OpenTypeSvgGlyphContextPaint{
      .fill = PaintServer::Solid(css::Color(fill)),
      .stroke = PaintServer::None(),
      .currentColor = fill,
  };
}

OpenTypeSvgGlyphContextPaint SolidGlyphContext(const css::RGBA& fill, const css::RGBA& stroke,
                                               const css::RGBA& currentColor) {
  return OpenTypeSvgGlyphContextPaint{
      .fill = PaintServer::Solid(css::Color(fill)),
      .stroke = PaintServer::Solid(css::Color(stroke)),
      .currentColor = currentColor,
  };
}

// A constant reference, with no comparison or alpha conversion in the fixture.
RendererBitmap SolidPatch(std::array<std::uint8_t, 4> color) {
  RendererBitmap expected;
  expected.dimensions = Vector2i(4, 4);
  expected.rowBytes = 16;
  for (int i = 0; i < 16; ++i) {
    expected.pixels.insert(expected.pixels.end(), color.begin(), color.end());
  }
  return expected;
}

/// The suite's emoji face with its SVG table replaced by one document for \p glyphIndex.
std::vector<std::uint8_t> FontWithGlyphDocument(int glyphIndex, std::string_view source) {
  return tests::WithSfntTable(LoadSvgGlyphRendererFont(), "SVG ",
                              tests::SvgGlyphTable(static_cast<std::uint16_t>(glyphIndex), source));
}

std::string_view AsText(const std::vector<std::uint8_t>& bytes) {
  return std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size());
}

FontManager& HostFontManager(Registry& registry) {
  return registry.ctx().contains<FontManager>() ? registry.ctx().get<FontManager>()
                                                : registry.ctx().emplace<FontManager>(registry);
}

/// Resolve glyph 5 of a trusted face whose only SVG document is \p source.
OpenTypeSvgGlyphResolution ResolveGlyphSource(std::string_view source) {
  SVGDocument document = MakeHostDocument();
  Registry& registry = document.registry();
  FontManager& fontManager = HostFontManager(registry);
  const FontHandle font =
      fontManager.loadFontData(FontWithGlyphDocument(5, source), FontDataTrust::Trusted);
  if (!font) {
    ADD_FAILURE() << "Could not load the SVG glyph font";
    return {};
  }
  return ResolveOpenTypeSvgGlyphDocument(registry, fontManager, font, 5);
}

RendererBitmap RenderGlyphDocument(std::string_view source,
                                   const OpenTypeSvgGlyphContextPaint& contextPaint) {
  const std::vector<std::uint8_t> fontBytes = FontWithGlyphDocument(5, source);
  SVGDocument document = MakeHostDocument();
  Registry& registry = document.registry();
  auto& fontManager = registry.ctx().contains<FontManager>()
                          ? registry.ctx().get<FontManager>()
                          : registry.ctx().emplace<FontManager>(registry);
  const FontHandle font = fontManager.loadFontData(fontBytes, FontDataTrust::Trusted);
  if (!font) {
    ADD_FAILURE() << "Could not load the SVG glyph font";
    return {};
  }
  std::unique_ptr<RendererInterface> renderer = CreateActiveRendererInstance();
  if (!renderer) {
    ADD_FAILURE() << "Renderer unavailable";
    return {};
  }
  RendererTextMaterializationBudget budget;
  renderer->beginFrame(RenderViewport{.size = Vector2d(96, 96), .devicePixelRatio = 1.0});
  const auto prepared = PrepareOpenTypeSvgGlyph(*renderer, registry, fontManager, font, 5, 64.0,
                                                Transform2d(), contextPaint, budget);
  if (!prepared) {
    ADD_FAILURE() << "Could not prepare the SVG glyph";
    return {};
  }
  TextGlyph glyph;
  glyph.xPosition = 16.0;
  glyph.yPosition = 80.0;
  if (!DrawPreparedOpenTypeSvgGlyph(*renderer, *prepared, OpenTypeSvgGlyphPlacementTransform(glyph),
                                    1.0)) {
    ADD_FAILURE() << "Could not draw the SVG glyph";
    return {};
  }
  renderer->endFrame();
  return renderer->takeSnapshot();
}

RendererBitmap OverlappingGlyphs(std::string_view elements) {
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  const std::string svg =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="96" height="96">
            <g font-family="Letters, ColorTest" font-size="64" fill="black">)svg" +
      std::string(elements) + "</g></svg>";
  auto parsed = parser::SVGParser::ParseSVG(svg, warnings);
  if (parsed.hasError()) {
    ADD_FAILURE() << "Could not parse the overlapping glyph control: " << parsed.error();
    return {};
  }
  SVGDocument document = std::move(parsed.result());
  Registry& registry = document.registry();
  auto& manager = registry.ctx().contains<FontManager>()
                      ? registry.ctx().get<FontManager>()
                      : registry.ctx().emplace<FontManager>(registry);

  const auto addFamily = [&](const char* name, std::vector<std::uint8_t> bytes) {
    css::FontFaceSource source;
    source.kind = css::FontFaceSource::Kind::Data;
    source.payload = std::make_shared<const std::vector<std::uint8_t>>(std::move(bytes));
    source.trusted = true;
    css::FontFace face;
    face.familyName = RcString(name);
    face.sources.push_back(std::move(source));
    manager.addFontFace(face);
  };
  std::ifstream letters(
      Runfiles::instance().Rlocation("third_party/resvg-test-suite/fonts/NotoSans-Regular.ttf"),
      std::ios::binary);
  addFamily("Letters", {std::istreambuf_iterator<char>(letters), std::istreambuf_iterator<char>()});
  // An opaque square covers the ordinary T when painted in second position.
  constexpr std::string_view kSquare = R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" id="glyph5">
        <rect x="0" y="-2048" width="2048" height="2048" fill="lime"/>
      </svg>)svg";
  addFamily("ColorTest", FontWithGlyphDocument(5, kSquare));
  auto renderer = CreateActiveRendererInstance();
  if (!renderer) {
    ADD_FAILURE() << "Renderer unavailable";
    return {};
  }
  (void)renderer->consumeReadbackStats();
  RendererDriver(*renderer).draw(document);
  EXPECT_THAT(renderer->resourceStats().textGlyphOccurrences, testing::Eq(2u));
  EXPECT_THAT(renderer->consumeReadbackStats().count, testing::Eq(0u));
  return renderer->takeSnapshot();
}

struct IntegratedGlyphRender {
  RendererBitmap bitmap;
  Box2d inkBounds;
};

/// Draw \p text, whose `ColorTest` family is the face \p fontBytes, and measure `#probe`. With
/// \p throughSnapshot, the document is recorded into a render snapshot that is then replayed.
IntegratedGlyphRender RenderIntegratedGlyphWithFont(std::string_view text,
                                                    std::vector<std::uint8_t> fontBytes,
                                                    bool throughSnapshot = false) {
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  const std::string source =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="128" height="128">)svg" +
      std::string(text) + "</svg>";
  auto parsed = parser::SVGParser::ParseSVG(source, warnings);
  if (parsed.hasError()) {
    ADD_FAILURE() << "Could not parse the SVG glyph integration scene: " << parsed.error();
    return {};
  }
  SVGDocument document = std::move(parsed.result());
  Registry& registry = document.registry();
  auto& manager = registry.ctx().contains<FontManager>()
                      ? registry.ctx().get<FontManager>()
                      : registry.ctx().emplace<FontManager>(registry);
  css::FontFaceSource fontSource;
  fontSource.kind = css::FontFaceSource::Kind::Data;
  fontSource.payload = std::make_shared<const std::vector<std::uint8_t>>(std::move(fontBytes));
  fontSource.trusted = true;
  css::FontFace face;
  face.familyName = "ColorTest";
  face.sources.push_back(std::move(fontSource));
  manager.addFontFace(face);

  const std::optional<SVGElement> textElement = document.querySelector("#probe");
  if (!textElement) {
    ADD_FAILURE() << "SVG glyph integration scene has no #probe text";
    return {};
  }
  const SVGTextElement textElementApi = textElement->cast<SVGTextElement>();
  std::unique_ptr<RendererInterface> renderer = CreateActiveRendererInstance();
  if (!renderer) {
    ADD_FAILURE() << "Renderer unavailable";
    return {};
  }
  (void)renderer->consumeReadbackStats();
  if (throughSnapshot) {
    RendererDriver driver(*renderer);
    const RenderSnapshot snapshot = driver.captureRenderSnapshot(document);
    driver.draw(snapshot);
  } else {
    RendererDriver(*renderer).draw(document);
  }
  EXPECT_THAT(renderer->consumeReadbackStats().count, testing::Eq(0u));
  return IntegratedGlyphRender{.bitmap = renderer->takeSnapshot(),
                               .inkBounds = textElementApi.inkBoundingBox()};
}

IntegratedGlyphRender RenderIntegratedGlyph(std::string_view text, std::string_view glyphDocument) {
  return RenderIntegratedGlyphWithFont(text, FontWithGlyphDocument(5, glyphDocument));
}

constexpr std::string_view kFullEmCurrentColorGlyph = R"svg(
  <svg xmlns="http://www.w3.org/2000/svg" id="glyph5">
    <rect x="0" y="-2048" width="2048" height="2048" fill="currentColor"/>
  </svg>)svg";

TEST(OpenTypeSvgGlyphRendererTest, TextInkBoundsAreExactlyTheGlyphsInk) {
  // 1024 by 512 design units in a 2048-unit em at 64 px: 32 by 16 px, with no padding.
  constexpr std::string_view kPartialGlyph = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" id="glyph5">
      <rect x="256" y="-1536" width="1024" height="512" fill="currentColor"/>
    </svg>)svg";
  const IntegratedGlyphRender rendered = RenderIntegratedGlyph(
      R"svg(<text id="probe" x="16" y="80" font-family="ColorTest" font-size="64"
                  color="lime">😀</text>)svg",
      kPartialGlyph);

  EXPECT_THAT(rendered.inkBounds, testing::Eq(Box2d::FromXYWH(24, 32, 32, 16)));
  editor::tests::CompareBitmapToBitmap(
      editor::tests::CropBitmap(rendered.bitmap, Vector2i(38, 38), Vector2i(4, 4)),
      SolidPatch({0, 255, 0, 255}), "svg_glyph_ink_bounds_rendered",
      editor::tests::PixelmatchIdentityParams());
  editor::tests::CompareBitmapToBitmap(
      editor::tests::CropBitmap(rendered.bitmap, Vector2i(38, 52), Vector2i(4, 4)),
      SolidPatch({0, 0, 0, 0}), "svg_glyph_ink_bounds_outside",
      editor::tests::PixelmatchIdentityParams());
}

// A glyph document is not drawn onto a canvas of its own, so a `background-color` on its root, the
// glyph element here, paints nothing: only the glyph's content is drawn, and its ink bounds are
// those of the content. The glyph document's canvas is the em square from the origin, below the
// baseline, so the content sits there too, and the gap between its two rects lies inside both the
// ink bounds and that square, where a background would show.
TEST(OpenTypeSvgGlyphRendererTest, GlyphRootBackgroundColorIsNotPainted) {
  constexpr std::string_view kGlyphContent = R"svg(
      <rect x="256" y="256" width="256" height="256" fill="currentColor"/>
      <rect x="1024" y="1024" width="256" height="256" fill="currentColor"/>
    </svg>)svg";
  const std::string text =
      R"svg(<text id="probe" x="16" y="40" font-family="ColorTest" font-size="64"
                  color="lime">😀</text>)svg";
  const IntegratedGlyphRender withBackground = RenderIntegratedGlyph(
      text, std::string(R"svg(<svg xmlns="http://www.w3.org/2000/svg" id="glyph5"
                                     style="background-color: #ff0000">)svg") +
                std::string(kGlyphContent));
  const IntegratedGlyphRender withoutBackground = RenderIntegratedGlyph(
      text, std::string(R"svg(<svg xmlns="http://www.w3.org/2000/svg" id="glyph5">)svg") +
                std::string(kGlyphContent));

  // 1024 by 1024 design units in a 2048-unit em at 64 px: 32 by 32 px from (24, 48).
  EXPECT_THAT(withBackground.inkBounds, testing::Eq(Box2d::FromXYWH(24, 48, 32, 32)));
  EXPECT_THAT(withoutBackground.inkBounds, testing::Eq(withBackground.inkBounds));
  editor::tests::CompareBitmapToBitmap(
      editor::tests::CropBitmap(withBackground.bitmap, Vector2i(26, 50), Vector2i(4, 4)),
      SolidPatch({0, 255, 0, 255}), "svg_glyph_root_background_content",
      editor::tests::PixelmatchIdentityParams());
  editor::tests::CompareBitmapToBitmap(
      editor::tests::CropBitmap(withBackground.bitmap, Vector2i(38, 62), Vector2i(4, 4)),
      SolidPatch({0, 0, 0, 0}), "svg_glyph_root_background_gap",
      editor::tests::PixelmatchIdentityParams());
  editor::tests::CompareBitmapToBitmap(withBackground.bitmap, withoutBackground.bitmap,
                                       "svg_glyph_root_background_whole",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST(OpenTypeSvgGlyphRendererTest, InkOutsideTheEmSquareIsBoundedAndDrawn) {
  constexpr std::string_view kOverflowGlyph = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" id="glyph5">
      <rect x="-512" y="-2560" width="3072" height="3072" fill="currentColor"/>
    </svg>)svg";
  const IntegratedGlyphRender rendered = RenderIntegratedGlyph(
      R"svg(<text id="probe" x="32" y="96" font-family="ColorTest" font-size="64"
                  color="lime">😀</text>)svg",
      kOverflowGlyph);

  EXPECT_THAT(rendered.inkBounds, testing::Eq(Box2d::FromXYWH(16, 16, 96, 96)));
  editor::tests::CompareBitmapToBitmap(
      editor::tests::CropBitmap(rendered.bitmap, Vector2i(20, 20), Vector2i(4, 4)),
      SolidPatch({0, 255, 0, 255}), "svg_glyph_overflow_rendered",
      editor::tests::PixelmatchIdentityParams());
}

TEST(OpenTypeSvgGlyphRendererTest, SvgGlyphCurrentColorComesFromItsTspan) {
  const IntegratedGlyphRender rendered = RenderIntegratedGlyph(
      R"svg(<text id="probe" x="16" y="80" font-family="ColorTest" font-size="64"
                  color="red"><tspan color="blue">😀</tspan></text>)svg",
      kFullEmCurrentColorGlyph);

  editor::tests::CompareBitmapToBitmap(
      editor::tests::CropBitmap(rendered.bitmap, Vector2i(40, 40), Vector2i(4, 4)),
      SolidPatch({0, 0, 255, 255}), "svg_glyph_tspan_current_color",
      editor::tests::PixelmatchIdentityParams());
}

TEST(OpenTypeSvgGlyphRendererTest, ContextStrokeOfASpanWithoutStrokeIsNone) {
  constexpr std::string_view kContextStrokeGlyph = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" id="glyph5">
      <rect x="0" y="-2048" width="2048" height="2048" fill="context-stroke"/>
    </svg>)svg";
  const IntegratedGlyphRender spanWithoutStroke = RenderIntegratedGlyph(
      R"svg(<text id="probe" x="16" y="80" font-family="ColorTest" font-size="64"
                  stroke="red"><tspan stroke="none">😀</tspan></text>)svg",
      kContextStrokeGlyph);
  editor::tests::CompareBitmapToBitmap(
      editor::tests::CropBitmap(spanWithoutStroke.bitmap, Vector2i(40, 40), Vector2i(4, 4)),
      SolidPatch({0, 0, 0, 0}), "svg_glyph_span_without_stroke",
      editor::tests::PixelmatchIdentityParams());

  const IntegratedGlyphRender spanWithStroke = RenderIntegratedGlyph(
      R"svg(<text id="probe" x="16" y="80" font-family="ColorTest" font-size="64"
                  stroke="red"><tspan stroke="blue">😀</tspan></text>)svg",
      kContextStrokeGlyph);
  editor::tests::CompareBitmapToBitmap(
      editor::tests::CropBitmap(spanWithStroke.bitmap, Vector2i(40, 40), Vector2i(4, 4)),
      SolidPatch({0, 0, 255, 255}), "svg_glyph_span_stroke",
      editor::tests::PixelmatchIdentityParams());
}

TEST(OpenTypeSvgGlyphRendererTest, CurrentColorContextPaintIsTheHostsColor) {
  constexpr std::string_view kContextFillGlyph = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" id="glyph5">
      <rect x="0" y="-2048" width="2048" height="2048" color="blue" fill="context-fill"/>
    </svg>)svg";
  constexpr std::string_view kContextStrokeGlyph = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" id="glyph5">
      <rect x="0" y="-2048" width="2048" height="2048" color="blue" fill="context-stroke"/>
    </svg>)svg";
  const IntegratedGlyphRender fill = RenderIntegratedGlyph(
      R"svg(<text id="probe" x="16" y="80" font-family="ColorTest" font-size="64"
                  color="red" fill="currentColor">😀</text>)svg",
      kContextFillGlyph);
  editor::tests::CompareBitmapToBitmap(
      editor::tests::CropBitmap(fill.bitmap, Vector2i(40, 40), Vector2i(4, 4)),
      SolidPatch({255, 0, 0, 255}), "svg_glyph_context_fill_current_color",
      editor::tests::PixelmatchIdentityParams());
  const IntegratedGlyphRender stroke = RenderIntegratedGlyph(
      R"svg(<text id="probe" x="16" y="80" font-family="ColorTest" font-size="64"
                  color="red" stroke="currentColor">😀</text>)svg",
      kContextStrokeGlyph);
  editor::tests::CompareBitmapToBitmap(
      editor::tests::CropBitmap(stroke.bitmap, Vector2i(40, 40), Vector2i(4, 4)),
      SolidPatch({255, 0, 0, 255}), "svg_glyph_context_stroke_current_color",
      editor::tests::PixelmatchIdentityParams());
}

TEST(OpenTypeSvgGlyphRendererTest, ColorAndOutlinePaintInTheSameOrderAsSeparateElements) {
  const auto lastColor = OverlappingGlyphs(R"(<text x="16 16" y="80">T😀</text>)");
  const auto lastOutline = OverlappingGlyphs(R"(<text x="16 16" y="80">😀T</text>)");
  const auto colorReference =
      OverlappingGlyphs(R"(<text x="16" y="80">T</text><text x="16" y="80">😀</text>)");
  const auto outlineReference =
      OverlappingGlyphs(R"(<text x="16" y="80">😀</text><text x="16" y="80">T</text>)");
  editor::tests::CompareBitmapToBitmap(lastColor, colorReference, "svg_glyph_over_outline",
                                       editor::tests::PixelmatchIdentityParams());
  editor::tests::CompareBitmapToBitmap(lastOutline, outlineReference, "outline_over_svg_glyph",
                                       editor::tests::PixelmatchIdentityParams());
  // Both samples lie inside the T's top bar and the overlapping square.
  editor::tests::CompareBitmapToBitmap(
      editor::tests::CropBitmap(colorReference, Vector2i(21, 35), Vector2i(4, 4)),
      SolidPatch({0, 255, 0, 255}), "svg_glyph_front", editor::tests::PixelmatchIdentityParams());
  editor::tests::CompareBitmapToBitmap(
      editor::tests::CropBitmap(outlineReference, Vector2i(21, 35), Vector2i(4, 4)),
      SolidPatch({0, 0, 0, 255}), "svg_glyph_back", editor::tests::PixelmatchIdentityParams());
}

TEST(OpenTypeSvgGlyphRendererTest, ContextPaintUsesUserAgentDefaultsAndAuthorOverrides) {
  constexpr std::string_view kInheritedFill = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" id="glyph5">
      <rect x="0" y="-2048" width="2048" height="2048"/>
    </svg>)svg";
  constexpr std::string_view kContextStroke = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" id="glyph5">
      <rect x="0" y="-2048" width="2048" height="2048" fill="context-stroke"/>
    </svg>)svg";
  constexpr std::string_view kInheritedStroke = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" id="glyph5">
      <rect x="256" y="-1792" width="1536" height="1536" fill="none" stroke-width="256"/>
    </svg>)svg";
  constexpr std::string_view kAuthoredStroke = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" id="glyph5">
      <rect x="256" y="-1792" width="1536" height="1536" fill="none" stroke="blue"
            stroke-width="128"/>
    </svg>)svg";
  constexpr std::string_view kAuthorOverride = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" id="glyph5">
      <style>:root { fill: #ff0000; }</style>
      <rect x="0" y="-2048" width="2048" height="2048"/>
    </svg>)svg";
  constexpr std::string_view kCurrentColor = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" id="glyph5">
      <rect x="0" y="-2048" width="2048" height="2048" fill="currentColor"/>
    </svg>)svg";
  constexpr std::string_view kAuthorColor = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" id="glyph5">
      <style>:root { color: #00ffff; }</style>
      <rect x="0" y="-2048" width="2048" height="2048" fill="currentColor"/>
    </svg>)svg";
  const OpenTypeSvgGlyphContextPaint context = SolidGlyphContext(
      css::RGBA(0, 255, 0, 255), css::RGBA(0, 0, 255, 255), css::RGBA(255, 0, 255, 255));
  const auto center = [](const RendererBitmap& bitmap) {
    return editor::tests::CropBitmap(bitmap, Vector2i(40, 40), Vector2i(4, 4));
  };
  editor::tests::CompareBitmapToBitmap(center(RenderGlyphDocument(kInheritedFill, context)),
                                       SolidPatch({0, 255, 0, 255}), "svg_glyph_context_fill",
                                       editor::tests::PixelmatchIdentityParams());
  editor::tests::CompareBitmapToBitmap(center(RenderGlyphDocument(kContextStroke, context)),
                                       SolidPatch({0, 0, 255, 255}), "svg_glyph_context_stroke",
                                       editor::tests::PixelmatchIdentityParams());
  editor::tests::CompareBitmapToBitmap(
      editor::tests::CropBitmap(RenderGlyphDocument(kInheritedStroke, context), Vector2i(22, 40),
                                Vector2i(4, 4)),
      SolidPatch({0, 0, 255, 255}), "svg_glyph_inherited_stroke",
      editor::tests::PixelmatchIdentityParams());
  editor::tests::CompareBitmapToBitmap(
      editor::tests::CropBitmap(
          RenderGlyphDocument(kAuthoredStroke, SolidGlyphContext(css::RGBA(0, 255, 0, 255))),
          Vector2i(22, 40), Vector2i(4, 4)),
      SolidPatch({0, 0, 255, 255}), "svg_glyph_authored_stroke",
      editor::tests::PixelmatchIdentityParams());
  editor::tests::CompareBitmapToBitmap(center(RenderGlyphDocument(kAuthorOverride, context)),
                                       SolidPatch({255, 0, 0, 255}), "svg_glyph_author_fill",
                                       editor::tests::PixelmatchIdentityParams());
  editor::tests::CompareBitmapToBitmap(center(RenderGlyphDocument(kCurrentColor, context)),
                                       SolidPatch({255, 0, 255, 255}), "svg_glyph_current_color",
                                       editor::tests::PixelmatchIdentityParams());
  editor::tests::CompareBitmapToBitmap(center(RenderGlyphDocument(kAuthorColor, context)),
                                       SolidPatch({0, 255, 255, 255}), "svg_glyph_author_color",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST(OpenTypeSvgGlyphRendererTest,
     CachedGlyphUpdatesCurrentColorAcrossDrawsAndHonorsAuthorOverrides) {
  constexpr std::string_view kSharedCurrentColorGlyph = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg">
      <defs>
        <linearGradient id="g">
          <stop offset="0" stop-color="currentColor"/>
          <stop offset="1" stop-color="currentColor"/>
        </linearGradient>
      </defs>
      <g id="glyph5">
        <rect x="0" y="-2048" width="1024" height="2048" fill="currentColor"/>
        <rect x="1024" y="-2048" width="1024" height="2048" fill="url(#g)"/>
      </g>
    </svg>)svg";
  constexpr std::string_view kAuthorStylesheetRootColorGlyph = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" id="glyph5">
      <style>:root { color: #00ffff; }</style>
      <rect x="0" y="-2048" width="2048" height="2048" fill="currentColor"/>
    </svg>)svg";
  constexpr std::string_view kAuthorAttributeRootColorGlyph = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" id="glyph5" color="#00ff00">
      <rect x="0" y="-2048" width="2048" height="2048" fill="currentColor"/>
    </svg>)svg";

  SVGDocument hostDocument = MakeHostDocument();
  Registry& registry = hostDocument.registry();
  FontManager& fontManager = HostFontManager(registry);
  const FontHandle dynamicFont = fontManager.loadFontData(
      FontWithGlyphDocument(5, kSharedCurrentColorGlyph), FontDataTrust::Trusted);
  const FontHandle stylesheetOverrideFont = fontManager.loadFontData(
      FontWithGlyphDocument(5, kAuthorStylesheetRootColorGlyph), FontDataTrust::Trusted);
  const FontHandle attributeOverrideFont = fontManager.loadFontData(
      FontWithGlyphDocument(5, kAuthorAttributeRootColorGlyph), FontDataTrust::Trusted);
  ASSERT_THAT(dynamicFont, testing::Ne(FontHandle()));
  ASSERT_THAT(stylesheetOverrideFont, testing::Ne(FontHandle()));
  ASSERT_THAT(attributeOverrideFont, testing::Ne(FontHandle()));

  const auto drawCachedGlyph = [&](FontHandle font, const css::RGBA& currentColor) {
    std::unique_ptr<RendererInterface> renderer = CreateActiveRendererInstance();
    EXPECT_THAT(renderer, testing::NotNull());
    if (!renderer) {
      return RendererBitmap{};
    }
    RendererTextMaterializationBudget budget;
    const OpenTypeSvgGlyphContextPaint context =
        SolidGlyphContext(css::RGBA(0, 0, 0, 255), css::RGBA(0, 0, 0, 255), currentColor);
    renderer->beginFrame(RenderViewport{.size = Vector2d(96, 96), .devicePixelRatio = 1.0});
    const auto prepared = PrepareOpenTypeSvgGlyph(*renderer, registry, fontManager, font, 5, 64.0,
                                                  Transform2d(), context, budget);
    EXPECT_THAT(prepared, testing::Optional(testing::_));
    if (!prepared) {
      renderer->endFrame();
      return RendererBitmap{};
    }
    TextGlyph glyph;
    glyph.xPosition = 16.0;
    glyph.yPosition = 80.0;
    EXPECT_THAT(DrawPreparedOpenTypeSvgGlyph(*renderer, *prepared,
                                             OpenTypeSvgGlyphPlacementTransform(glyph), 1.0),
                testing::IsTrue());
    renderer->endFrame();
    return renderer->takeSnapshot();
  };

  const RendererBitmap firstDynamic = drawCachedGlyph(dynamicFont, css::RGBA(255, 0, 255, 255));
  const RendererBitmap secondDynamic = drawCachedGlyph(dynamicFont, css::RGBA(255, 255, 0, 255));
  editor::tests::CompareBitmapToBitmap(
      editor::tests::CropBitmap(firstDynamic, Vector2i(28, 40), Vector2i(4, 4)),
      SolidPatch({255, 0, 255, 255}), "svg_glyph_cached_current_color_first_fill",
      editor::tests::PixelmatchIdentityParams());
  editor::tests::CompareBitmapToBitmap(
      editor::tests::CropBitmap(firstDynamic, Vector2i(60, 40), Vector2i(4, 4)),
      SolidPatch({255, 0, 255, 255}), "svg_glyph_cached_current_color_first_gradient",
      editor::tests::PixelmatchIdentityParams());
  editor::tests::CompareBitmapToBitmap(
      editor::tests::CropBitmap(secondDynamic, Vector2i(28, 40), Vector2i(4, 4)),
      SolidPatch({255, 255, 0, 255}), "svg_glyph_cached_current_color_second_fill",
      editor::tests::PixelmatchIdentityParams());
  editor::tests::CompareBitmapToBitmap(
      editor::tests::CropBitmap(secondDynamic, Vector2i(60, 40), Vector2i(4, 4)),
      SolidPatch({255, 255, 0, 255}), "svg_glyph_cached_current_color_second_gradient",
      editor::tests::PixelmatchIdentityParams());

  const RendererBitmap firstStylesheetOverride =
      drawCachedGlyph(stylesheetOverrideFont, css::RGBA(255, 0, 255, 255));
  const RendererBitmap secondStylesheetOverride =
      drawCachedGlyph(stylesheetOverrideFont, css::RGBA(255, 255, 0, 255));
  editor::tests::CompareBitmapToBitmap(
      editor::tests::CropBitmap(firstStylesheetOverride, Vector2i(40, 40), Vector2i(4, 4)),
      SolidPatch({0, 255, 255, 255}), "svg_glyph_cached_author_stylesheet_color_first",
      editor::tests::PixelmatchIdentityParams());
  editor::tests::CompareBitmapToBitmap(
      editor::tests::CropBitmap(secondStylesheetOverride, Vector2i(40, 40), Vector2i(4, 4)),
      SolidPatch({0, 255, 255, 255}), "svg_glyph_cached_author_stylesheet_color_second",
      editor::tests::PixelmatchIdentityParams());

  const RendererBitmap firstAttributeOverride =
      drawCachedGlyph(attributeOverrideFont, css::RGBA(255, 0, 255, 255));
  const RendererBitmap secondAttributeOverride =
      drawCachedGlyph(attributeOverrideFont, css::RGBA(255, 255, 0, 255));
  editor::tests::CompareBitmapToBitmap(
      editor::tests::CropBitmap(firstAttributeOverride, Vector2i(40, 40), Vector2i(4, 4)),
      SolidPatch({0, 255, 0, 255}), "svg_glyph_cached_author_attribute_color_first",
      editor::tests::PixelmatchIdentityParams());
  editor::tests::CompareBitmapToBitmap(
      editor::tests::CropBitmap(secondAttributeOverride, Vector2i(40, 40), Vector2i(4, 4)),
      SolidPatch({0, 255, 0, 255}), "svg_glyph_cached_author_attribute_color_second",
      editor::tests::PixelmatchIdentityParams());
}

TEST(OpenTypeSvgGlyphRendererTest, AuthoredRootOverflowHiddenIsOverriddenToVisible) {
  constexpr std::string_view kOverflowHiddenRootGlyph = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" id="glyph5" overflow="hidden">
      <rect x="-512" y="-2560" width="3072" height="3072" fill="currentColor"/>
    </svg>)svg";
  const IntegratedGlyphRender rendered = RenderIntegratedGlyph(
      R"svg(<text id="probe" x="32" y="96" font-family="ColorTest" font-size="64"
                  color="lime">😀</text>)svg",
      kOverflowHiddenRootGlyph);

  EXPECT_THAT(rendered.inkBounds, testing::Eq(Box2d::FromXYWH(16, 16, 96, 96)));
  editor::tests::CompareBitmapToBitmap(
      editor::tests::CropBitmap(rendered.bitmap, Vector2i(20, 20), Vector2i(4, 4)),
      SolidPatch({0, 255, 0, 255}), "svg_glyph_overflow_hidden_root_rendered",
      editor::tests::PixelmatchIdentityParams());
}

TEST(OpenTypeSvgGlyphRendererTest, PreparesBackendNativePayloadAndDrawsAtBaseline) {
  SVGDocument document = MakeHostDocument();
  Registry& registry = document.registry();
  auto& fontManager = registry.ctx().contains<FontManager>()
                          ? registry.ctx().get<FontManager>()
                          : registry.ctx().emplace<FontManager>(registry);
  const FontHandle font =
      fontManager.loadFontData(LoadSvgGlyphRendererFont(), FontDataTrust::Trusted);
  ASSERT_THAT(font, testing::Ne(FontHandle()));

  std::unique_ptr<RendererInterface> renderer = CreateActiveRendererInstance();
  ASSERT_THAT(renderer, testing::NotNull());
  RendererTextMaterializationBudget budget;
  renderer->beginFrame(RenderViewport{.size = Vector2d(96, 96), .devicePixelRatio = 1.0});
  (void)renderer->consumeReadbackStats();
  const std::optional<PreparedOpenTypeSvgGlyph> prepared = PrepareOpenTypeSvgGlyph(
      *renderer, registry, fontManager, font, /*glyphIndex=*/5,
      /*pixelEmSize=*/64.0, Transform2d(), SolidGlyphContext(css::RGBA(0, 0, 0, 255)), budget);
  ASSERT_THAT(prepared, testing::Optional(testing::_));
  EXPECT_THAT(prepared->targetRect.bottomRight.y, testing::Gt(5.0))
      << "the emoji descends below its OpenType baseline";
  if (ActiveRendererBackend() == RendererBackend::Geode) {
    EXPECT_THAT(prepared->image.textureSnapshot(), testing::NotNull());
    EXPECT_THAT(renderer->consumeReadbackStats().count, testing::Eq(0));
  } else {
    EXPECT_THAT(prepared->image.textureSnapshot(), testing::IsNull());
  }
  TextGlyph glyph;
  glyph.xPosition = 16.0;
  glyph.yPosition = 80.0;
  EXPECT_THAT(DrawPreparedOpenTypeSvgGlyph(*renderer, *prepared,
                                           OpenTypeSvgGlyphPlacementTransform(glyph), 1.0),
              testing::IsTrue());
  renderer->endFrame();
  // The face is a circle filled with #FFCC4D. This crop is above its eyes.
  editor::tests::CompareBitmapToBitmap(
      editor::tests::CropBitmap(renderer->takeSnapshot(), Vector2i(46, 38), Vector2i(4, 4)),
      SolidPatch({255, 204, 77, 255}), "svg_glyph_baseline",
      editor::tests::PixelmatchIdentityParams());
}

TEST(OpenTypeSvgGlyphRendererTest, RasterExtentTracksNontrivialDeviceScaleAndPhase) {
  SVGDocument document = MakeHostDocument();
  Registry& registry = document.registry();
  auto& fontManager = registry.ctx().contains<FontManager>()
                          ? registry.ctx().get<FontManager>()
                          : registry.ctx().emplace<FontManager>(registry);
  const FontHandle font =
      fontManager.loadFontData(LoadSvgGlyphRendererFont(), FontDataTrust::Trusted);
  ASSERT_THAT(font, testing::Ne(FontHandle()));
  std::unique_ptr<RendererInterface> renderer = CreateActiveRendererInstance();
  ASSERT_THAT(renderer, testing::NotNull());
  RendererTextMaterializationBudget budget;
  const Transform2d deviceFromGlyph = Transform2d::Scale(1.5) * Transform2d::Translate(0.25, 0.5);
  const std::optional<PreparedOpenTypeSvgGlyph> prepared =
      PrepareOpenTypeSvgGlyph(*renderer, registry, fontManager, font, 5, 64.0, deviceFromGlyph,
                              SolidGlyphContext(css::RGBA(0, 0, 0, 255)), budget);
  ASSERT_THAT(prepared, testing::Optional(testing::_));
  EXPECT_THAT(prepared->image.dimensions().x, testing::Gt(90));
  EXPECT_THAT(prepared->image.dimensions().y, testing::Gt(90));
  EXPECT_THAT(prepared->targetRect.bottomRight.y, testing::Gt(5.0));
}

TEST(OpenTypeSvgGlyphRendererTest, InterruptibleTextStopsInsideAGlyphAndCanBeDrawnAgain) {
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  auto parsed = parser::SVGParser::ParseSVG(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="96" height="96">
        <text x="8" y="70" font-size="32" font-family="ColorTest">😀😃</text>
      </svg>)svg",
      warnings);
  ASSERT_THAT(parsed.hasError(), testing::IsFalse());
  SVGDocument document = std::move(parsed.result());
  Registry& registry = document.registry();
  auto& manager = registry.ctx().contains<FontManager>()
                      ? registry.ctx().get<FontManager>()
                      : registry.ctx().emplace<FontManager>(registry);
  css::FontFaceSource source;
  source.kind = css::FontFaceSource::Kind::Data;
  source.payload = std::make_shared<const std::vector<std::uint8_t>>(LoadSvgGlyphRendererFont());
  source.trusted = true;
  css::FontFace face;
  face.familyName = "ColorTest";
  face.sources.push_back(std::move(source));
  manager.addFontFace(face);

  auto renderer = CreateActiveRendererInstance();
  ASSERT_THAT(renderer, testing::NotNull());
  RendererDriver driver(*renderer);
  const RenderViewport viewport{.size = Vector2d(96, 96), .devicePixelRatio = 1.0};
  // Ignore captures made by earlier tests on the shared device.
  (void)renderer->consumeReadbackStats();
  // Only cancel inside the glyph path, once the glyph image has been reserved. A single positive
  // poll must survive later cleanup.
  bool interrupted = false;
  const auto stopDuringGlyph = [&] {
    if (!interrupted && renderer->resourceStats().textMaterializationBytes > 0) {
      interrupted = true;
      return true;
    }
    return false;
  };
  EXPECT_THAT(driver.drawInterruptibly(document, viewport, Transform2d(), stopDuringGlyph),
              testing::IsFalse());
  EXPECT_THAT(interrupted, testing::IsTrue());
  EXPECT_THAT(renderer->resourceStats().textMaterializationBudgetRejected, testing::IsFalse());
  EXPECT_THAT(renderer->consumeReadbackStats().count, testing::Eq(0u));
  const auto cancelled = renderer->takeSnapshot();
  ASSERT_THAT(cancelled.dimensions, testing::Eq(Vector2i(96, 96)));
  RendererBitmap transparent;
  transparent.dimensions = Vector2i(96, 96);
  transparent.rowBytes = 96 * 4;
  transparent.pixels.resize(96 * transparent.rowBytes);
  editor::tests::CompareBitmapToBitmap(cancelled, transparent, "svg_glyph_cancelled",
                                       editor::tests::PixelmatchIdentityParams());
  (void)renderer->consumeReadbackStats();
  EXPECT_THAT(driver.drawInterruptibly(document, viewport, Transform2d(), {}), testing::IsTrue());
  EXPECT_THAT(renderer->consumeReadbackStats().count, testing::Eq(0u));
  editor::tests::CompareBitmapToBitmap(
      editor::tests::CropBitmap(renderer->takeSnapshot(), Vector2i(22, 48), Vector2i(4, 4)),
      SolidPatch({255, 204, 77, 255}), "svg_glyph_retry",
      editor::tests::PixelmatchIdentityParams());
}

TEST(OpenTypeSvgGlyphRendererTest, CancellationPublishesNoPayload) {
  SVGDocument document = MakeHostDocument();
  Registry& registry = document.registry();
  auto& fontManager = registry.ctx().contains<FontManager>()
                          ? registry.ctx().get<FontManager>()
                          : registry.ctx().emplace<FontManager>(registry);
  const FontHandle font =
      fontManager.loadFontData(LoadSvgGlyphRendererFont(), FontDataTrust::Trusted);
  ASSERT_THAT(font, testing::Ne(FontHandle()));
  std::unique_ptr<RendererInterface> renderer = CreateActiveRendererInstance();
  ASSERT_THAT(renderer, testing::NotNull());
  RendererTextMaterializationBudget budget;
  const OpenTypeSvgGlyphContextPaint context = SolidGlyphContext(css::RGBA(0, 0, 0, 255));
  EXPECT_THAT(PrepareOpenTypeSvgGlyph(*renderer, registry, fontManager, font, 5, 64.0,
                                      Transform2d(), context, budget, [] { return true; }),
              testing::Eq(std::nullopt));
  EXPECT_THAT(PrepareOpenTypeSvgGlyph(*renderer, registry, fontManager, font, 5, 64.0,
                                      Transform2d(), context, budget),
              testing::Optional(testing::_))
      << "a cancelled operation must not persist its callback into the cached document";
}

/// Render a 300 by 300 scene in the suite's 200-unit view box with the unmodified emoji face.
RendererBitmap RenderSuiteScaleScene(std::string_view body) {
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  const std::string source =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="300" height="300" viewBox="0 0 200 200")svg"
      R"svg( font-family="ColorTest" font-size="20">)svg" +
      std::string(body) + "</svg>";
  auto parsed = parser::SVGParser::ParseSVG(source, warnings);
  if (parsed.hasError()) {
    ADD_FAILURE() << "Could not parse the scene: " << parsed.error();
    return {};
  }
  SVGDocument document = std::move(parsed.result());
  css::FontFaceSource fontSource;
  fontSource.kind = css::FontFaceSource::Kind::Data;
  fontSource.payload =
      std::make_shared<const std::vector<std::uint8_t>>(LoadSvgGlyphRendererFont());
  fontSource.trusted = true;
  css::FontFace face;
  face.familyName = "ColorTest";
  face.sources.push_back(std::move(fontSource));
  HostFontManager(document.registry()).addFontFace(face);
  std::unique_ptr<RendererInterface> renderer = CreateActiveRendererInstance();
  if (!renderer) {
    ADD_FAILURE() << "Renderer unavailable";
    return {};
  }
  RendererDriver(*renderer).draw(document);
  return renderer->takeSnapshot();
}

TEST(OpenTypeSvgGlyphRendererTest, GlyphImageEqualsItsArtworkDrawnInTheHostDocument) {
  // Glyph 6 has one-pixel features at this size, which expose any sub-pixel phase error between
  // the glyph image and artwork rasterized in place.
  Registry registry;
  FontManager manager(registry);
  const FontHandle font = manager.loadFontData(LoadSvgGlyphRendererFont(), FontDataTrust::Trusted);
  ASSERT_THAT(font, testing::Ne(FontHandle()));
  const auto metrics = QueryOpenTypeSvgGlyph(manager, font, 6);
  ASSERT_THAT(metrics, testing::Optional(testing::_));
  const auto decoded = DecodeOpenTypeSvgGlyph(manager, *metrics);
  ASSERT_THAT(decoded, testing::Optional(testing::_));
  std::string artwork(AsText(decoded->bytes));
  constexpr std::string_view kRootStart =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" id="glyph6">)svg";
  constexpr std::string_view kRootEnd = "</svg>";
  ASSERT_THAT(artwork, testing::StartsWith(kRootStart));
  ASSERT_THAT(artwork, testing::EndsWith(kRootEnd));
  artwork = artwork.substr(kRootStart.size(), artwork.size() - kRootStart.size() - kRootEnd.size());

  // One em is 20 user units of 2048 design units.
  const RendererBitmap inPlace = RenderSuiteScaleScene(
      R"svg(<g transform="translate(100.3 100.6) scale(0.009765625)">)svg" + artwork + "</g>");
  const RendererBitmap asGlyph =
      RenderSuiteScaleScene(R"svg(<text x="100.3" y="100.6">😁</text>)svg");
  RendererBitmap blank;
  blank.dimensions = Vector2i(300, 300);
  blank.rowBytes = 300 * 4;
  blank.pixels.resize(300 * blank.rowBytes);
  auto measure = editor::tests::PixelmatchIdentityParams();
  measure.maxMismatchedPixels = std::numeric_limits<int>::max();
  int inkPixels = -1;
  editor::tests::CompareBitmapToBitmap(inPlace, blank, "svg_glyph_inline_signal", measure,
                                       &inkPixels);
  ASSERT_THAT(inkPixels, testing::Gt(500));
  // Byte-exact on the software renderer. The GPU renderer resolves the glyph image with its own
  // multisample coverage, so it gets the suite's default comparison.
  editor::tests::CompareBitmapToBitmap(asGlyph, inPlace, "svg_glyph_equals_inline",
                                       ActiveRendererBackend() == RendererBackend::Geode
                                           ? editor::tests::BitmapGoldenCompareParams{}
                                           : editor::tests::PixelmatchIdentityParams());
}

TEST(OpenTypeSvgGlyphRendererTest, InternalStyleAndReferencesDraw) {
  constexpr std::string_view kGlyph = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" id="glyph5">
      <style>#allowed { fill: #00ff00; }</style>
      <defs><rect id="allowed" x="0" y="-2048" width="2048" height="2048"/></defs>
      <use href="#allowed"/>
    </svg>)svg";
  editor::tests::CompareBitmapToBitmap(
      editor::tests::CropBitmap(
          RenderGlyphDocument(kGlyph, SolidGlyphContext(css::RGBA(0, 0, 0, 255))), Vector2i(46, 46),
          Vector2i(4, 4)),
      SolidPatch({0, 255, 0, 255}), "svg_glyph_style", editor::tests::PixelmatchIdentityParams());
}

TEST(OpenTypeSvgGlyphRendererTest, ExternalReferencesLoadNothingAndAddNoInk) {
  // Neither reference can be fetched: the glyph document has no resource loader.
  constexpr std::string_view kGlyph = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" id="glyph5">
      <style>@import url("https://invalid.example/glyph.css");</style>
      <use href="https://invalid.example/glyph.svg#shape"/>
      <rect x="512" y="-1024" width="512" height="512" fill="lime"/>
    </svg>)svg";
  const OpenTypeSvgGlyphResolution resolution = ResolveGlyphSource(kGlyph);
  ASSERT_THAT(resolution.eligible, testing::IsTrue());
  EXPECT_THAT(resolution.inkBounds, testing::Optional(Box2d::FromXYWH(512, -1024, 512, 512)));
}

TEST(OpenTypeSvgGlyphRendererTest, OnlyTheGlyphsOwnElementOfASharedDocumentIsDrawn) {
  // The root carries no glyph id, so the glyph is its `glyph5` element alone, drawn through a
  // reference. The sibling glyph covers the whole em and must contribute nothing.
  constexpr std::string_view kShared = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg">
      <defs><rect id="square" width="1024" height="1024"/></defs>
      <g id="glyph5" fill="lime"><use href="#square" x="512" y="-1536"/></g>
      <g id="glyph6"><rect x="0" y="-2048" width="2048" height="2048" fill="red"/></g>
    </svg>)svg";
  const OpenTypeSvgGlyphResolution resolution = ResolveGlyphSource(kShared);
  ASSERT_THAT(resolution.eligible, testing::IsTrue());
  EXPECT_THAT(resolution.inkBounds, testing::Optional(Box2d::FromXYWH(512, -1536, 1024, 1024)));

  const RendererBitmap bitmap =
      RenderGlyphDocument(kShared, SolidGlyphContext(css::RGBA(0, 0, 0, 255)));
  editor::tests::CompareBitmapToBitmap(
      editor::tests::CropBitmap(bitmap, Vector2i(46, 46), Vector2i(4, 4)),
      SolidPatch({0, 255, 0, 255}), "svg_glyph_shared_own",
      editor::tests::PixelmatchIdentityParams());
  editor::tests::CompareBitmapToBitmap(
      editor::tests::CropBitmap(bitmap, Vector2i(20, 70), Vector2i(4, 4)), SolidPatch({0, 0, 0, 0}),
      "svg_glyph_shared_sibling", editor::tests::PixelmatchIdentityParams());
}

TEST(OpenTypeSvgGlyphRendererTest, DocumentWithoutTheGlyphsElementIsIneligible) {
  EXPECT_THAT(ResolveGlyphSource(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" id="glyph7">
      <rect x="0" y="-2048" width="2048" height="2048" fill="lime"/>
    </svg>)svg")
                  .eligible,
              testing::IsFalse());
}

TEST(OpenTypeSvgGlyphRendererTest, GlyphThatDrawsNothingIsEligibleWithoutInk) {
  const OpenTypeSvgGlyphResolution resolution = ResolveGlyphSource(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" id="glyph5"><defs/></svg>)svg");
  EXPECT_THAT(resolution.eligible, testing::IsTrue());
  EXPECT_THAT(resolution.inkBounds, testing::Eq(std::nullopt));
}

TEST(OpenTypeSvgGlyphRendererTest, ForbiddenOrUnboundableContentMakesTheGlyphIneligible) {
  struct Case {
    const char* name;
    const char* content;
  };
  // Each sits beside a full-em square that would otherwise make the glyph eligible.
  const Case cases[] = {
      {"text", R"svg(<text x="0" y="0">A</text>)svg"},
      {"nested text", R"svg(<g><defs><text id="t">😀</text></defs></g>)svg"},
      {"script", R"svg(<script>ignored()</script>)svg"},
      {"link", R"svg(<a href="https://invalid.example/"><rect width="8" height="8"/></a>)svg"},
      {"foreignObject", R"svg(<foreignObject width="8" height="8"/>)svg"},
      {"switch", R"svg(<switch><rect width="8" height="8"/></switch>)svg"},
      {"font", R"svg(<font/>)svg"},
      {"view", R"svg(<view id="v"/>)svg"},
      {"external image",
       R"svg(<image href="https://invalid.example/glyph.png" width="8" height="8"/>)svg"},
      {"embedded image",
       R"svg(<image width="8" height="8" href="data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg'/%3E"/>)svg"},
      {"filter", R"svg(<filter id="f"><feGaussianBlur stdDeviation="64"/></filter>
                       <rect width="8" height="8" filter="url(#f)"/>)svg"},
      {"non-scaling stroke",
       R"svg(<rect width="8" height="8" stroke="red" vector-effect="non-scaling-stroke"/>)svg"},
      {"malformed", R"svg(<rect width="8" height="8">)svg"},
  };
  for (const Case& testCase : cases) {
    SCOPED_TRACE(testCase.name);
    const std::string source =
        R"svg(<svg xmlns="http://www.w3.org/2000/svg" id="glyph5">)svg"
        R"svg(<rect x="0" y="-2048" width="2048" height="2048" fill="lime"/>)svg" +
        std::string(testCase.content) + "</svg>";
    SVGDocument document = MakeHostDocument();
    Registry& registry = document.registry();
    FontManager& fontManager = HostFontManager(registry);
    const FontHandle font =
        fontManager.loadFontData(FontWithGlyphDocument(5, source), FontDataTrust::Trusted);
    ASSERT_THAT(font, testing::Ne(FontHandle()));
    EXPECT_THAT(ResolveOpenTypeSvgGlyphDocument(registry, fontManager, font, 5).eligible,
                testing::IsFalse());

    std::unique_ptr<RendererInterface> renderer = CreateActiveRendererInstance();
    ASSERT_THAT(renderer, testing::NotNull());
    RendererTextMaterializationBudget budget;
    renderer->beginFrame(RenderViewport{.size = Vector2d(96, 96), .devicePixelRatio = 1.0});
    EXPECT_THAT(
        PrepareOpenTypeSvgGlyph(*renderer, registry, fontManager, font, 5, 64.0, Transform2d(),
                                SolidGlyphContext(css::RGBA(0, 0, 0, 255)), budget),
        testing::Eq(std::nullopt));
    renderer->endFrame();
  }
}

/// A glyph document of exactly \p elements elements: the root, one square and empty groups. The
/// groups carry no attributes, so the element bound applies before the parsed payload bound.
std::string DocumentWithElements(std::size_t elements) {
  std::string source =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" id="glyph5"><rect width="8" height="8"/>)svg";
  for (std::size_t element = 2; element < elements; ++element) {
    source += "<g/>";
  }
  return source + "</svg>";
}

TEST(OpenTypeSvgGlyphRendererTest, ElementCountIsBounded) {
  const OpenTypeSvgGlyphResolution atBound =
      ResolveGlyphSource(DocumentWithElements(OpenTypeSvgGlyphLimits::kMaximumElements));
  EXPECT_THAT(atBound.eligible, testing::IsTrue());
  EXPECT_THAT(atBound.inkBounds, testing::Optional(Box2d::FromXYWH(0, 0, 8, 8)));
  EXPECT_THAT(ResolveGlyphSource(DocumentWithElements(OpenTypeSvgGlyphLimits::kMaximumElements + 1))
                  .eligible,
              testing::IsFalse());
}

std::string SharedDocumentWithElements(std::size_t elements) {
  std::string source =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg"><rect id="glyph5" x="0" y="-2048" width="2048" height="2048" fill="lime"/>)svg";
  for (std::size_t element = 2; element < elements; ++element) {
    source += "<g/>";
  }
  return source + "</svg>";
}

TEST(OpenTypeSvgGlyphRendererTest, SharedDocumentElementCountExcludesSynthesizedUse) {
  const std::string atBoundSource =
      SharedDocumentWithElements(OpenTypeSvgGlyphLimits::kMaximumElements);
  const OpenTypeSvgGlyphResolution atBound = ResolveGlyphSource(atBoundSource);
  EXPECT_THAT(atBound.eligible, testing::IsTrue());
  EXPECT_THAT(atBound.inkBounds, testing::Optional(Box2d::FromXYWH(0, -2048, 2048, 2048)));
  const RendererBitmap bitmap =
      RenderGlyphDocument(atBoundSource, SolidGlyphContext(css::RGBA(0, 255, 0, 255)));
  editor::tests::CompareBitmapToBitmap(
      editor::tests::CropBitmap(bitmap, Vector2i(40, 40), Vector2i(4, 4)),
      SolidPatch({0, 255, 0, 255}), "svg_glyph_shared_at_element_bound",
      editor::tests::PixelmatchIdentityParams());
  EXPECT_THAT(
      ResolveGlyphSource(SharedDocumentWithElements(OpenTypeSvgGlyphLimits::kMaximumElements + 1))
          .eligible,
      testing::IsFalse());
}

/// A glyph document whose stylesheet has \p rules rules, ahead of the glyph's square.
std::string DocumentWithStyleRules(std::size_t rules) {
  std::string source = R"svg(<svg xmlns="http://www.w3.org/2000/svg"><style>)svg";
  for (std::size_t rule = 0; rule < rules; ++rule) {
    source += ".c" + std::to_string(rule) + "{fill:red}";
  }
  return source + R"svg(</style><rect id="glyph5" width="8" height="8"/></svg>)svg";
}

/// A glyph document whose one style rule has \p declarations declarations.
std::string DocumentWithStyleDeclarations(std::size_t declarations) {
  std::string source = R"svg(<svg xmlns="http://www.w3.org/2000/svg"><style>rect{)svg";
  for (std::size_t declaration = 0; declaration < declarations; ++declaration) {
    source += "fill:red;";
  }
  return source + R"svg(}</style><rect id="glyph5" width="8" height="8"/></svg>)svg";
}

TEST(OpenTypeSvgGlyphRendererTest,
     StylesheetPastItsRuleOrDeclarationBoundMakesTheDocumentIneligible) {
  // The CSS parser keeps 4,096 rules of a stylesheet and 4,096 declarations of a rule and drops
  // the rest, so a sheet past either bound would be applied incomplete. Today the parsed payload
  // preflight refuses such a sheet first, since it counts up to 512 bytes per source byte against
  // the 4 MiB bound; the stylesheet check keeps the outcome if that estimate changes.
  EXPECT_THAT(ResolveGlyphSource(DocumentWithStyleRules(64)).eligible, testing::IsTrue());
  EXPECT_THAT(ResolveGlyphSource(DocumentWithStyleDeclarations(64)).eligible, testing::IsTrue());
  EXPECT_THAT(ResolveGlyphSource(DocumentWithStyleRules(4097)).eligible, testing::IsFalse());
  EXPECT_THAT(ResolveGlyphSource(DocumentWithStyleDeclarations(4097)).eligible, testing::IsFalse());
}

/// A glyph document whose deepest element, a square, is at \p depth; the root is at depth one.
std::string DocumentWithDepth(std::size_t depth) {
  std::string source = R"svg(<svg xmlns="http://www.w3.org/2000/svg" id="glyph5">)svg";
  for (std::size_t level = 2; level < depth; ++level) {
    source += "<g>";
  }
  source += R"svg(<rect width="8" height="8"/>)svg";
  for (std::size_t level = 2; level < depth; ++level) {
    source += "</g>";
  }
  return source + "</svg>";
}

TEST(OpenTypeSvgGlyphRendererTest, ElementDepthIsBounded) {
  EXPECT_THAT(
      ResolveGlyphSource(DocumentWithDepth(OpenTypeSvgGlyphLimits::kMaximumElementDepth)).eligible,
      testing::IsTrue());
  EXPECT_THAT(
      ResolveGlyphSource(DocumentWithDepth(OpenTypeSvgGlyphLimits::kMaximumElementDepth + 1))
          .eligible,
      testing::IsFalse());
}

constexpr std::string_view kPaddedHead =
    R"svg(<svg xmlns="http://www.w3.org/2000/svg" id="glyph5"><rect width="8" height="8"/><!--)svg";
constexpr std::string_view kPaddedTail = "--></svg>";

/// A glyph document padded with spaces inside a comment to exactly \p bytes.
std::string DocumentWithBytes(std::size_t bytes) {
  return std::string(kPaddedHead) +
         std::string(bytes - kPaddedHead.size() - kPaddedTail.size(), ' ') +
         std::string(kPaddedTail);
}

TEST(OpenTypeSvgGlyphRendererTest, DocumentBytesAreBounded) {
  const OpenTypeSvgGlyphResolution atBound =
      ResolveGlyphSource(DocumentWithBytes(kMaximumOpenTypeSvgGlyphDocumentBytes));
  EXPECT_THAT(atBound.eligible, testing::IsTrue());
  EXPECT_THAT(atBound.workBytes, testing::Eq(2 * kMaximumOpenTypeSvgGlyphDocumentBytes));

  const OpenTypeSvgGlyphResolution overBound =
      ResolveGlyphSource(DocumentWithBytes(kMaximumOpenTypeSvgGlyphDocumentBytes + 1));
  EXPECT_THAT(overBound.eligible, testing::IsFalse());
  EXPECT_THAT(overBound.workBytes, testing::Eq(0u)) << "an oversized document is never read";
}

TEST(OpenTypeSvgGlyphRendererTest, SpanEffectGroupsShareTheTextRootsGlyphSelection) {
  // Glyphs 5 to 9 each have a document of the largest admitted size. Resolving one spends twice
  // its bytes, so a text root draws its first four distinct glyphs from documents and the fifth
  // as an outline.
  std::vector<std::string> documents;
  for (int glyph = 5; glyph <= 9; ++glyph) {
    const std::string head =
        R"svg(<svg xmlns="http://www.w3.org/2000/svg" id="glyph)svg" + std::to_string(glyph) +
        R"svg("><rect y="-2048" width="2048" height="2048" fill="lime"/><!--)svg";
    documents.push_back(
        head +
        std::string(kMaximumOpenTypeSvgGlyphDocumentBytes - head.size() - kPaddedTail.size(), ' ') +
        std::string(kPaddedTail));
    ASSERT_THAT(documents.back().size(), testing::Eq(kMaximumOpenTypeSvgGlyphDocumentBytes));
  }
  const auto font = [&] {
    return tests::WithSfntTable(LoadSvgGlyphRendererFont(), "SVG ",
                                tests::SvgGlyphTableWithDocuments(5, documents));
  };
  // U+1F600, U+1F601, U+1F603, U+1F90C and U+1F90F are glyphs 5 to 9 of the face.
  const auto scene = [](std::string_view firstSpanAttributes) {
    return R"svg(<defs><clipPath id="all"><rect width="128" height="48"/></clipPath></defs>
                 <text id="probe" x="4 28 52 76 100" y="36" font-family="ColorTest"
                       font-size="20"><tspan )svg" +
           std::string(firstSpanAttributes) + R"svg(>😀</tspan>😁😃🤌🤏</text>)svg";
  };
  // The clipped span is drawn in an effect group of its own, apart from the rest of the text.
  const IntegratedGlyphRender grouped =
      RenderIntegratedGlyphWithFont(scene(R"svg(clip-path="url(#all)")svg"), font());
  const IntegratedGlyphRender single = RenderIntegratedGlyphWithFont(scene(""), font());
  // Replay loads its own faces, so the recorded selection must carry over to them.
  const IntegratedGlyphRender replayed = RenderIntegratedGlyphWithFont(
      scene(R"svg(clip-path="url(#all)")svg"), font(), /*throughSnapshot=*/true);

  const auto at = [](const RendererBitmap& bitmap, int x) {
    return editor::tests::CropBitmap(bitmap, Vector2i(x, 24), Vector2i(4, 4));
  };
  for (const auto* rendered : {&single, &grouped, &replayed}) {
    const char* name = rendered == &single    ? "single"
                       : rendered == &grouped ? "grouped"
                                              : "replayed";
    editor::tests::CompareBitmapToBitmap(at(rendered->bitmap, 12), SolidPatch({0, 255, 0, 255}),
                                         std::string("first_glyph_from_its_document_") + name,
                                         editor::tests::PixelmatchIdentityParams());
    const RendererBitmap fifth = at(rendered->bitmap, 108);
    EXPECT_THAT(fifth.pixels, testing::Ne(SolidPatch({0, 255, 0, 255}).pixels))
        << name << ": the fifth distinct glyph is past the text root's document bytes";
  }
  editor::tests::CompareBitmapToBitmap(at(grouped.bitmap, 108), at(single.bitmap, 108),
                                       "grouped_fifth_glyph_matches_single_draw",
                                       editor::tests::PixelmatchIdentityParams());
  editor::tests::CompareBitmapToBitmap(at(replayed.bitmap, 108), at(single.bitmap, 108),
                                       "replayed_fifth_glyph_matches_single_draw",
                                       editor::tests::PixelmatchIdentityParams());
  EXPECT_THAT(grouped.inkBounds, testing::Eq(single.inkBounds));
}

TEST(OpenTypeSvgGlyphRendererTest, CompressedDocumentIsBoundedByItsDecodedBytes) {
  const auto compressed = [](std::size_t decodedBytes) {
    return tests::GzipWithSpaceRun(
        kPaddedHead, decodedBytes - kPaddedHead.size() - kPaddedTail.size(), kPaddedTail);
  };
  const std::vector<std::uint8_t> atBound = compressed(kMaximumOpenTypeSvgGlyphDocumentBytes);
  ASSERT_THAT(atBound.size(), testing::Lt(kMaximumOpenTypeSvgGlyphDocumentBytes / 64));
  const OpenTypeSvgGlyphResolution resolved = ResolveGlyphSource(AsText(atBound));
  EXPECT_THAT(resolved.eligible, testing::IsTrue());
  EXPECT_THAT(resolved.inkBounds, testing::Optional(Box2d::FromXYWH(0, 0, 8, 8)));
  EXPECT_THAT(resolved.workBytes,
              testing::Eq(atBound.size() + kMaximumOpenTypeSvgGlyphDocumentBytes));

  const std::vector<std::uint8_t> overBound = compressed(kMaximumOpenTypeSvgGlyphDocumentBytes + 1);
  const OpenTypeSvgGlyphResolution refused = ResolveGlyphSource(AsText(overBound));
  EXPECT_THAT(refused.eligible, testing::IsFalse());
  EXPECT_THAT(refused.workBytes,
              testing::Eq(overBound.size() + kMaximumOpenTypeSvgGlyphDocumentBytes))
      << "a refused decode is charged as if it had produced a full document";
}

TEST(OpenTypeSvgGlyphRendererTest, GlyphImageDimensionIsBounded) {
  // A full-em-wide, eight-unit-tall bar. Its image is the scaled ink plus one pixel a side.
  constexpr std::string_view kBar = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" id="glyph5">
      <rect x="0" y="-8" width="2048" height="8" fill="lime"/>
    </svg>)svg";
  SVGDocument document = MakeHostDocument();
  Registry& registry = document.registry();
  FontManager& fontManager = HostFontManager(registry);
  const FontHandle font =
      fontManager.loadFontData(FontWithGlyphDocument(5, kBar), FontDataTrust::Trusted);
  ASSERT_THAT(font, testing::Ne(FontHandle()));
  std::unique_ptr<RendererInterface> renderer = CreateActiveRendererInstance();
  ASSERT_THAT(renderer, testing::NotNull());
  RendererTextMaterializationBudget budget;
  const OpenTypeSvgGlyphContextPaint context = SolidGlyphContext(css::RGBA(0, 0, 0, 255));
  const double atBound = OpenTypeSvgGlyphLimits::kMaximumRasterDimension - 2.0;
  renderer->beginFrame(RenderViewport{.size = Vector2d(96, 96), .devicePixelRatio = 1.0});
  const std::optional<PreparedOpenTypeSvgGlyph> widest = PrepareOpenTypeSvgGlyph(
      *renderer, registry, fontManager, font, 5, atBound, Transform2d(), context, budget);
  ASSERT_THAT(widest, testing::Optional(testing::_));
  EXPECT_THAT(widest->image.dimensions().x,
              testing::Eq(OpenTypeSvgGlyphLimits::kMaximumRasterDimension));
  EXPECT_THAT(PrepareOpenTypeSvgGlyph(*renderer, registry, fontManager, font, 5, atBound + 1.0,
                                      Transform2d(), context, budget),
              testing::Eq(std::nullopt));
  renderer->endFrame();
}

/// An `SVG ` table with one record spanning `[startGlyph, endGlyph]` backed by \p source.
std::vector<std::uint8_t> FontWithSharedGlyphRangeDocument(std::uint16_t startGlyph,
                                                           std::uint16_t endGlyph,
                                                           std::string_view source) {
  std::vector<std::uint8_t> table;
  tests::AppendBe16(table, 0u);
  tests::AppendBe32(table, 10u);
  tests::AppendBe32(table, 0u);
  tests::AppendBe16(table, 1u);
  tests::AppendBe16(table, startGlyph);
  tests::AppendBe16(table, endGlyph);
  tests::AppendBe32(table, 14u);
  tests::AppendBe32(table, static_cast<std::uint32_t>(source.size()));
  table.insert(table.end(), source.begin(), source.end());
  return tests::WithSfntTable(LoadSvgGlyphRendererFont(), "SVG ", std::move(table));
}

RendererBitmap DrawGlyphFromLoadedFont(Registry& hostRegistry, const FontManager& fontManager,
                                       FontHandle font, int glyphIndex,
                                       const OpenTypeSvgGlyphContextPaint& contextPaint) {
  std::unique_ptr<RendererInterface> renderer = CreateActiveRendererInstance();
  EXPECT_THAT(renderer, testing::NotNull());
  if (!renderer) {
    return {};
  }
  RendererTextMaterializationBudget budget;
  renderer->beginFrame(RenderViewport{.size = Vector2d(96, 96), .devicePixelRatio = 1.0});
  const std::optional<PreparedOpenTypeSvgGlyph> prepared =
      PrepareOpenTypeSvgGlyph(*renderer, hostRegistry, fontManager, font, glyphIndex, 64.0,
                              Transform2d(), contextPaint, budget);
  EXPECT_THAT(prepared, testing::Optional(testing::_)) << "glyph " << glyphIndex;
  if (!prepared) {
    renderer->endFrame();
    return {};
  }
  TextGlyph glyph;
  glyph.xPosition = 16.0;
  glyph.yPosition = 80.0;
  EXPECT_THAT(DrawPreparedOpenTypeSvgGlyph(*renderer, *prepared,
                                           OpenTypeSvgGlyphPlacementTransform(glyph), 1.0),
              testing::IsTrue());
  renderer->endFrame();
  return renderer->takeSnapshot();
}

TEST(OpenTypeSvgGlyphRendererTest, SharedDocumentRootOpacityAppliesWithoutDrawingSiblings) {
  constexpr std::string_view kSharedOneTwo = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" opacity="0.5">
      <g id="glyph1">
        <rect x="0" y="-2048" width="1024" height="2048" fill="#00ff00"/>
      </g>
      <g id="glyph2">
        <rect x="1024" y="-2048" width="1024" height="2048" fill="#ff0000"/>
      </g>
    </svg>)svg";
  constexpr std::string_view kSingleGlyphOne = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" id="glyph1" opacity="0.5">
      <rect x="0" y="-2048" width="1024" height="2048" fill="#00ff00"/>
    </svg>)svg";
  constexpr std::string_view kSingleGlyphTwo = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" id="glyph2" opacity="0.5">
      <rect x="1024" y="-2048" width="1024" height="2048" fill="#ff0000"/>
    </svg>)svg";

  SVGDocument hostDocument = MakeHostDocument();
  Registry& registry = hostDocument.registry();
  FontManager& fontManager = HostFontManager(registry);
  const FontHandle sharedFont = fontManager.loadFontData(
      FontWithSharedGlyphRangeDocument(1, 2, kSharedOneTwo), FontDataTrust::Trusted);
  const FontHandle refOneFont =
      fontManager.loadFontData(FontWithGlyphDocument(1, kSingleGlyphOne), FontDataTrust::Trusted);
  const FontHandle refTwoFont =
      fontManager.loadFontData(FontWithGlyphDocument(2, kSingleGlyphTwo), FontDataTrust::Trusted);
  ASSERT_THAT(sharedFont, testing::Ne(FontHandle()));
  ASSERT_THAT(refOneFont, testing::Ne(FontHandle()));
  ASSERT_THAT(refTwoFont, testing::Ne(FontHandle()));

  const OpenTypeSvgGlyphContextPaint black = SolidGlyphContext(css::RGBA(0, 0, 0, 255));
  const RendererBitmap firstOne =
      DrawGlyphFromLoadedFont(registry, fontManager, sharedFont, 1, black);
  const RendererBitmap firstTwo =
      DrawGlyphFromLoadedFont(registry, fontManager, sharedFont, 2, black);
  const RendererBitmap repeatOne =
      DrawGlyphFromLoadedFont(registry, fontManager, sharedFont, 1, black);
  const RendererBitmap expectedOne =
      DrawGlyphFromLoadedFont(registry, fontManager, refOneFont, 1, black);
  const RendererBitmap expectedTwo =
      DrawGlyphFromLoadedFont(registry, fontManager, refTwoFont, 2, black);

  editor::tests::CompareBitmapToBitmap(firstOne, expectedOne, "shared_root_opacity_glyph1",
                                       editor::tests::PixelmatchIdentityParams());
  editor::tests::CompareBitmapToBitmap(firstTwo, expectedTwo, "shared_root_opacity_glyph2",
                                       editor::tests::PixelmatchIdentityParams());
  editor::tests::CompareBitmapToBitmap(repeatOne, expectedOne, "shared_root_opacity_glyph1_repeat",
                                       editor::tests::PixelmatchIdentityParams());
  editor::tests::CompareBitmapToBitmap(
      editor::tests::CropBitmap(firstOne, Vector2i(56, 40), Vector2i(4, 4)),
      SolidPatch({0, 0, 0, 0}), "shared_root_opacity_glyph1_excludes_glyph2",
      editor::tests::PixelmatchIdentityParams());
  editor::tests::CompareBitmapToBitmap(
      editor::tests::CropBitmap(firstTwo, Vector2i(24, 40), Vector2i(4, 4)),
      SolidPatch({0, 0, 0, 0}), "shared_root_opacity_glyph2_excludes_glyph1",
      editor::tests::PixelmatchIdentityParams());

  constexpr std::string_view kSharedFiveSix = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" opacity="0.5">
      <g id="glyph5">
        <rect x="0" y="-2048" width="1024" height="2048" fill="#00ff00"/>
      </g>
      <g id="glyph6">
        <rect x="1024" y="-2048" width="1024" height="2048" fill="#ff0000"/>
      </g>
    </svg>)svg";
  constexpr std::string_view kSingleGlyphFive = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" id="glyph5" opacity="0.5">
      <rect x="0" y="-2048" width="1024" height="2048" fill="#00ff00"/>
    </svg>)svg";
  constexpr std::string_view kTextFive =
      R"svg(<rect width="128" height="128" fill="white"/>
            <text id="probe" x="16" y="80" font-family="ColorTest" font-size="64">😀</text>)svg";
  const IntegratedGlyphRender integratedSharedFive = RenderIntegratedGlyphWithFont(
      kTextFive, FontWithSharedGlyphRangeDocument(5, 6, kSharedFiveSix));
  const IntegratedGlyphRender integratedRefFive =
      RenderIntegratedGlyph(kTextFive, kSingleGlyphFive);
  EXPECT_THAT(integratedSharedFive.inkBounds, testing::Eq(Box2d::FromXYWH(16, 16, 32, 64)));
  EXPECT_THAT(integratedSharedFive.inkBounds, testing::Eq(integratedRefFive.inkBounds));
  editor::tests::CompareBitmapToBitmap(integratedSharedFive.bitmap, integratedRefFive.bitmap,
                                       "shared_root_opacity_integrated_glyph5",
                                       editor::tests::PixelmatchIdentityParams());
  editor::tests::CompareBitmapToBitmap(
      editor::tests::CropBitmap(integratedSharedFive.bitmap, Vector2i(56, 40), Vector2i(4, 4)),
      SolidPatch({255, 255, 255, 255}), "shared_root_opacity_integrated_excludes_sibling",
      editor::tests::PixelmatchIdentityParams());
}

TEST(OpenTypeSvgGlyphRendererTest, IntermediateGroupAncestorEffectsApplyToPixelsAndInkBounds) {
  constexpr std::string_view kTextFive =
      R"svg(<text id="probe" x="16" y="80" font-family="ColorTest" font-size="64">😀</text>)svg";

  // Case 1: Intermediate <g> carrying opacity, transform, and inherited fill.
  constexpr std::string_view kTransformedOpacityShared = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg">
      <g opacity="0.5" transform="translate(256 -512) scale(0.5)" fill="#00ff00">
        <rect id="glyph5" x="0" y="-2048" width="2048" height="1024"/>
        <rect id="glyph6" x="0" y="-1024" width="2048" height="1024" fill="#ff0000"/>
      </g>
    </svg>)svg";
  constexpr std::string_view kTransformedOpacitySingle = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" id="glyph5">
      <g opacity="0.5" transform="translate(256 -512) scale(0.5)" fill="#00ff00">
        <rect x="0" y="-2048" width="2048" height="1024"/>
      </g>
    </svg>)svg";
  const IntegratedGlyphRender transformedShared = RenderIntegratedGlyphWithFont(
      kTextFive, FontWithSharedGlyphRangeDocument(5, 6, kTransformedOpacityShared));
  const IntegratedGlyphRender transformedSingle =
      RenderIntegratedGlyph(kTextFive, kTransformedOpacitySingle);
  EXPECT_THAT(transformedShared.inkBounds, testing::Eq(Box2d::FromXYWH(24, 32, 32, 16)));
  EXPECT_THAT(transformedShared.inkBounds, testing::Eq(transformedSingle.inkBounds));
  editor::tests::CompareBitmapToBitmap(transformedShared.bitmap, transformedSingle.bitmap,
                                       "ancestor_group_transform_opacity_whole",
                                       editor::tests::PixelmatchIdentityParams());
  editor::tests::CompareBitmapToBitmap(
      editor::tests::CropBitmap(transformedShared.bitmap, Vector2i(38, 52), Vector2i(4, 4)),
      SolidPatch({0, 0, 0, 0}), "ancestor_group_transform_opacity_outside_ink",
      editor::tests::PixelmatchIdentityParams());

  // Case 2: Intermediate <g> carrying clip-path.
  constexpr std::string_view kClippedShared = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg">
      <defs>
        <clipPath id="window">
          <rect x="256" y="-1536" width="1024" height="512"/>
        </clipPath>
      </defs>
      <g clip-path="url(#window)">
        <rect id="glyph5" x="0" y="-2048" width="2048" height="2048" fill="lime"/>
        <rect id="glyph6" x="0" y="-2048" width="2048" height="2048" fill="red"/>
      </g>
    </svg>)svg";
  constexpr std::string_view kClippedSingle = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" id="glyph5">
      <defs>
        <clipPath id="window">
          <rect x="256" y="-1536" width="1024" height="512"/>
        </clipPath>
      </defs>
      <g clip-path="url(#window)">
        <rect x="0" y="-2048" width="2048" height="2048" fill="lime"/>
      </g>
    </svg>)svg";
  const IntegratedGlyphRender clippedShared = RenderIntegratedGlyphWithFont(
      kTextFive, FontWithSharedGlyphRangeDocument(5, 6, kClippedShared));
  const IntegratedGlyphRender clippedSingle = RenderIntegratedGlyph(kTextFive, kClippedSingle);
  EXPECT_THAT(clippedShared.inkBounds, testing::Eq(Box2d::FromXYWH(24, 32, 32, 16)));
  EXPECT_THAT(clippedSingle.inkBounds, testing::Eq(Box2d::FromXYWH(24, 32, 32, 16)));
  editor::tests::CompareBitmapToBitmap(clippedShared.bitmap, clippedSingle.bitmap,
                                       "ancestor_group_clip_path_whole",
                                       editor::tests::PixelmatchIdentityParams());
  editor::tests::CompareBitmapToBitmap(
      editor::tests::CropBitmap(clippedShared.bitmap, Vector2i(38, 38), Vector2i(4, 4)),
      SolidPatch({0, 255, 0, 255}), "ancestor_group_clip_path_inside",
      editor::tests::PixelmatchIdentityParams());
  editor::tests::CompareBitmapToBitmap(
      editor::tests::CropBitmap(clippedShared.bitmap, Vector2i(18, 18), Vector2i(4, 4)),
      SolidPatch({0, 0, 0, 0}), "ancestor_group_clip_path_outside",
      editor::tests::PixelmatchIdentityParams());

  // Case 3: Intermediate <g> carrying mask.
  constexpr std::string_view kMaskedShared = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg">
      <defs>
        <mask id="cutout" maskUnits="userSpaceOnUse" x="256" y="-1536" width="1024" height="512">
          <rect x="256" y="-1536" width="1024" height="512" fill="white"/>
        </mask>
      </defs>
      <g mask="url(#cutout)">
        <rect id="glyph5" x="0" y="-2048" width="2048" height="2048" fill="lime"/>
        <rect id="glyph6" x="0" y="-2048" width="2048" height="2048" fill="red"/>
      </g>
    </svg>)svg";
  constexpr std::string_view kMaskedSingle = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" id="glyph5">
      <defs>
        <mask id="cutout" maskUnits="userSpaceOnUse" x="256" y="-1536" width="1024" height="512">
          <rect x="256" y="-1536" width="1024" height="512" fill="white"/>
        </mask>
      </defs>
      <g mask="url(#cutout)">
        <rect x="0" y="-2048" width="2048" height="2048" fill="lime"/>
      </g>
    </svg>)svg";
  const IntegratedGlyphRender maskedShared = RenderIntegratedGlyphWithFont(
      kTextFive, FontWithSharedGlyphRangeDocument(5, 6, kMaskedShared));
  const IntegratedGlyphRender maskedSingle = RenderIntegratedGlyph(kTextFive, kMaskedSingle);
  EXPECT_THAT(maskedShared.inkBounds, testing::Eq(Box2d::FromXYWH(24, 32, 32, 16)));
  EXPECT_THAT(maskedSingle.inkBounds, testing::Eq(Box2d::FromXYWH(24, 32, 32, 16)));
  editor::tests::CompareBitmapToBitmap(maskedShared.bitmap, maskedSingle.bitmap,
                                       "ancestor_group_mask_whole",
                                       editor::tests::PixelmatchIdentityParams());
  editor::tests::CompareBitmapToBitmap(
      editor::tests::CropBitmap(maskedShared.bitmap, Vector2i(38, 38), Vector2i(4, 4)),
      SolidPatch({0, 255, 0, 255}), "ancestor_group_mask_inside",
      editor::tests::PixelmatchIdentityParams());
  editor::tests::CompareBitmapToBitmap(
      editor::tests::CropBitmap(maskedShared.bitmap, Vector2i(18, 18), Vector2i(4, 4)),
      SolidPatch({0, 0, 0, 0}), "ancestor_group_mask_outside",
      editor::tests::PixelmatchIdentityParams());
}

TEST(OpenTypeSvgGlyphRendererTest, AncestorFilterRejectsOnlyAffectedGlyphsInSharedDocument) {
  constexpr std::string_view kTextFive =
      R"svg(<text id="probe" x="16" y="80" font-family="ColorTest" font-size="64"
                  fill="blue">😀</text>)svg";
  constexpr std::string_view kTextSix =
      R"svg(<text id="probe" x="16" y="80" font-family="ColorTest" font-size="64"
                  fill="blue">😁</text>)svg";

  // Outline-only reference: glyph 0 has a dummy record so glyphs 5 and 6 have no SVG entries and
  // draw their TrueType outlines from the same face.
  const std::vector<std::uint8_t> outlineOnlyFontBytes =
      FontWithGlyphDocument(0, R"svg(<svg xmlns="http://www.w3.org/2000/svg" id="glyph0"/>)svg");
  const IntegratedGlyphRender outlineRefFive =
      RenderIntegratedGlyphWithFont(kTextFive, outlineOnlyFontBytes);
  const IntegratedGlyphRender outlineRefSix =
      RenderIntegratedGlyphWithFont(kTextSix, outlineOnlyFontBytes);
  EXPECT_THAT(outlineRefFive.inkBounds,
              testing::Property("isEmpty", &Box2d::isEmpty, testing::IsFalse()));
  EXPECT_THAT(outlineRefSix.inkBounds,
              testing::Property("isEmpty", &Box2d::isEmpty, testing::IsFalse()));

  // Subcase 1: Filter on root <svg> rejects every glyph in the shared document.
  constexpr std::string_view kRootFilteredShared = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" filter="url(#f)">
      <defs><filter id="f"><feGaussianBlur stdDeviation="8"/></filter></defs>
      <g><path id="glyph5" d="M0 -2048 H2048 V0 H0 Z" fill="red"/></g>
      <g><path id="glyph6" d="M0 -2048 H2048 V0 H0 Z" fill="lime"/></g>
    </svg>)svg";
  const std::vector<std::uint8_t> rootFilteredFontBytes =
      FontWithSharedGlyphRangeDocument(5, 6, kRootFilteredShared);
  {
    SVGDocument host = MakeHostDocument();
    Registry& registry = host.registry();
    FontManager& fontManager = HostFontManager(registry);
    const FontHandle font = fontManager.loadFontData(rootFilteredFontBytes, FontDataTrust::Trusted);
    ASSERT_THAT(font, testing::Ne(FontHandle()));
    EXPECT_THAT(
        ResolveOpenTypeSvgGlyphDocument(registry, fontManager, font, 5),
        testing::Field("eligible", &OpenTypeSvgGlyphResolution::eligible, testing::IsFalse()));
    EXPECT_THAT(
        ResolveOpenTypeSvgGlyphDocument(registry, fontManager, font, 6),
        testing::Field("eligible", &OpenTypeSvgGlyphResolution::eligible, testing::IsFalse()));
  }
  const IntegratedGlyphRender rootFilteredFive =
      RenderIntegratedGlyphWithFont(kTextFive, rootFilteredFontBytes);
  const IntegratedGlyphRender rootFilteredSix =
      RenderIntegratedGlyphWithFont(kTextSix, rootFilteredFontBytes);
  EXPECT_THAT(rootFilteredFive.inkBounds, testing::Eq(outlineRefFive.inkBounds));
  EXPECT_THAT(rootFilteredSix.inkBounds, testing::Eq(outlineRefSix.inkBounds));
  editor::tests::CompareBitmapToBitmap(rootFilteredFive.bitmap, outlineRefFive.bitmap,
                                       "root_filter_glyph5_falls_back_to_outline",
                                       editor::tests::PixelmatchIdentityParams());
  editor::tests::CompareBitmapToBitmap(rootFilteredSix.bitmap, outlineRefSix.bitmap,
                                       "root_filter_glyph6_falls_back_to_outline",
                                       editor::tests::PixelmatchIdentityParams());

  // Subcase 2: Filter on one <g> rejects only glyphs inside that <g>; sibling <g> glyphs still
  // render their SVG glyph artwork.
  constexpr std::string_view kBranchFilteredOneTwo = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg">
      <defs><filter id="f"><feGaussianBlur stdDeviation="8"/></filter></defs>
      <g filter="url(#f)">
        <path id="glyph1" d="M0 -2048 H2048 V0 H0 Z" fill="red"/>
      </g>
      <g>
        <path id="glyph2" d="M256 -1536 H1280 V-1024 H256 Z" fill="lime"/>
      </g>
    </svg>)svg";
  {
    SVGDocument host = MakeHostDocument();
    Registry& registry = host.registry();
    FontManager& fontManager = HostFontManager(registry);
    const FontHandle font = fontManager.loadFontData(
        FontWithSharedGlyphRangeDocument(1, 2, kBranchFilteredOneTwo), FontDataTrust::Trusted);
    ASSERT_THAT(font, testing::Ne(FontHandle()));
    EXPECT_THAT(
        ResolveOpenTypeSvgGlyphDocument(registry, fontManager, font, 1),
        testing::Field("eligible", &OpenTypeSvgGlyphResolution::eligible, testing::IsFalse()));
    EXPECT_THAT(
        ResolveOpenTypeSvgGlyphDocument(registry, fontManager, font, 2),
        testing::AllOf(
            testing::Field("eligible", &OpenTypeSvgGlyphResolution::eligible, testing::IsTrue()),
            testing::Field("inkBounds", &OpenTypeSvgGlyphResolution::inkBounds,
                           testing::Optional(Box2d::FromXYWH(256, -1536, 1024, 512)))));
  }

  constexpr std::string_view kBranchFilteredFiveSix = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg">
      <defs><filter id="f"><feGaussianBlur stdDeviation="8"/></filter></defs>
      <g filter="url(#f)">
        <path id="glyph5" d="M0 -2048 H2048 V0 H0 Z" fill="red"/>
      </g>
      <g>
        <path id="glyph6" d="M256 -1536 H1280 V-1024 H256 Z" fill="lime"/>
      </g>
    </svg>)svg";
  const std::vector<std::uint8_t> branchFilteredFontBytes =
      FontWithSharedGlyphRangeDocument(5, 6, kBranchFilteredFiveSix);
  const IntegratedGlyphRender branchFilteredFive =
      RenderIntegratedGlyphWithFont(kTextFive, branchFilteredFontBytes);
  const IntegratedGlyphRender branchFilteredSix =
      RenderIntegratedGlyphWithFont(kTextSix, branchFilteredFontBytes);
  EXPECT_THAT(branchFilteredFive.inkBounds, testing::Eq(outlineRefFive.inkBounds));
  editor::tests::CompareBitmapToBitmap(branchFilteredFive.bitmap, outlineRefFive.bitmap,
                                       "branch_filter_glyph5_falls_back_to_outline",
                                       editor::tests::PixelmatchIdentityParams());
  EXPECT_THAT(branchFilteredSix.inkBounds, testing::Eq(Box2d::FromXYWH(24, 32, 32, 16)));
  editor::tests::CompareBitmapToBitmap(
      editor::tests::CropBitmap(branchFilteredSix.bitmap, Vector2i(38, 38), Vector2i(4, 4)),
      SolidPatch({0, 255, 0, 255}), "branch_filter_sibling_glyph6_renders_svg",
      editor::tests::PixelmatchIdentityParams());
  editor::tests::CompareBitmapToBitmap(
      editor::tests::CropBitmap(branchFilteredSix.bitmap, Vector2i(38, 52), Vector2i(4, 4)),
      SolidPatch({0, 0, 0, 0}), "branch_filter_sibling_glyph6_outside_ink",
      editor::tests::PixelmatchIdentityParams());
}

TEST(OpenTypeSvgGlyphRendererTest,
     SynthesizedUseForDefsAndSymbolPreservesAncestorEffectsAndHostContextFill) {
  constexpr std::string_view kHostTextFive =
      R"svg(<rect width="128" height="128" fill="white"/>
            <text id="probe" x="16" y="80" font-family="ColorTest" font-size="64"
                  fill="#00ff00">😀</text>)svg";
  constexpr std::string_view kHostTextSix =
      R"svg(<rect width="128" height="128" fill="white"/>
            <text id="probe" x="16" y="80" font-family="ColorTest" font-size="64"
                  fill="#00ff00">😁</text>)svg";

  // Case (a): #glyph5 (fill="context-fill") and #glyph6 (unpainted, inherits <g> fill) inside
  // <defs> under an effect <g opacity="0.5" transform="..." fill="#ff0000">. The synthesized
  // <use> must inherit <g>'s opacity and transform while keeping setsContextColors = false so
  // context-fill resolves to the host <text>'s #00ff00 rather than <g>'s #ff0000.
  constexpr std::string_view kDefsShared = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg">
      <g opacity="0.5" transform="translate(256 -512) scale(0.5)" fill="#ff0000">
        <defs>
          <rect id="glyph5" x="0" y="-2048" width="2048" height="1024" fill="context-fill"/>
          <rect id="glyph6" x="0" y="-1024" width="2048" height="1024"/>
        </defs>
      </g>
    </svg>)svg";
  constexpr std::string_view kDefsExpectedFive = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" id="glyph5">
      <g opacity="0.5" transform="translate(256 -512) scale(0.5)">
        <rect x="0" y="-2048" width="2048" height="1024" fill="#00ff00"/>
      </g>
    </svg>)svg";
  constexpr std::string_view kDefsExpectedSix = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" id="glyph6">
      <g opacity="0.5" transform="translate(256 -512) scale(0.5)">
        <rect x="0" y="-1024" width="2048" height="1024" fill="#ff0000"/>
      </g>
    </svg>)svg";
  const std::vector<std::uint8_t> defsSharedFont =
      FontWithSharedGlyphRangeDocument(5, 6, kDefsShared);
  const IntegratedGlyphRender defsFive =
      RenderIntegratedGlyphWithFont(kHostTextFive, defsSharedFont);
  const IntegratedGlyphRender defsRefFive = RenderIntegratedGlyph(kHostTextFive, kDefsExpectedFive);
  EXPECT_THAT(defsFive.inkBounds, testing::Eq(Box2d::FromXYWH(24, 32, 32, 16)));
  EXPECT_THAT(defsFive.inkBounds, testing::Eq(defsRefFive.inkBounds));
  editor::tests::CompareBitmapToBitmap(defsFive.bitmap, defsRefFive.bitmap,
                                       "defs_synthesized_use_glyph5_context_fill",
                                       editor::tests::PixelmatchIdentityParams());
  editor::tests::CompareBitmapToBitmap(
      editor::tests::CropBitmap(defsFive.bitmap, Vector2i(38, 52), Vector2i(4, 4)),
      SolidPatch({255, 255, 255, 255}), "defs_synthesized_use_glyph5_excludes_glyph6",
      editor::tests::PixelmatchIdentityParams());

  const IntegratedGlyphRender defsSix = RenderIntegratedGlyphWithFont(kHostTextSix, defsSharedFont);
  const IntegratedGlyphRender defsRefSix =
      RenderIntegratedGlyphWithFont(kHostTextSix, FontWithGlyphDocument(6, kDefsExpectedSix));
  EXPECT_THAT(defsSix.inkBounds, testing::Eq(Box2d::FromXYWH(24, 48, 32, 16)));
  EXPECT_THAT(defsSix.inkBounds, testing::Eq(defsRefSix.inkBounds));
  editor::tests::CompareBitmapToBitmap(defsSix.bitmap, defsRefSix.bitmap,
                                       "defs_synthesized_use_glyph6_inherits_group_fill",
                                       editor::tests::PixelmatchIdentityParams());

  // Case (b): <symbol id="glyphN" overflow="visible"> under a shared <svg opacity="0.5"> and
  // <g clip-path="url(#window)"> ancestor chain.
  constexpr std::string_view kSymbolShared = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" opacity="0.5">
      <defs>
        <clipPath id="window">
          <rect x="256" y="-1536" width="1024" height="512"/>
        </clipPath>
      </defs>
      <g clip-path="url(#window)">
        <symbol id="glyph5" overflow="visible">
          <rect x="0" y="-2048" width="2048" height="2048" fill="context-fill"/>
        </symbol>
        <symbol id="glyph6" overflow="visible">
          <rect x="0" y="-2048" width="2048" height="2048" fill="#0000ff"/>
        </symbol>
      </g>
    </svg>)svg";
  constexpr std::string_view kSymbolExpectedFive = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" id="glyph5" opacity="0.5">
      <defs>
        <clipPath id="window">
          <rect x="256" y="-1536" width="1024" height="512"/>
        </clipPath>
      </defs>
      <g clip-path="url(#window)">
        <rect x="0" y="-2048" width="2048" height="2048" fill="#00ff00"/>
      </g>
    </svg>)svg";
  const IntegratedGlyphRender symbolFive = RenderIntegratedGlyphWithFont(
      kHostTextFive, FontWithSharedGlyphRangeDocument(5, 6, kSymbolShared));
  const IntegratedGlyphRender symbolRefFive =
      RenderIntegratedGlyph(kHostTextFive, kSymbolExpectedFive);
  EXPECT_THAT(symbolFive.inkBounds, testing::Eq(Box2d::FromXYWH(24, 32, 32, 16)));
  EXPECT_THAT(symbolFive.inkBounds, testing::Eq(symbolRefFive.inkBounds));
  editor::tests::CompareBitmapToBitmap(symbolFive.bitmap, symbolRefFive.bitmap,
                                       "symbol_synthesized_use_glyph5_effects",
                                       editor::tests::PixelmatchIdentityParams());
  editor::tests::CompareBitmapToBitmap(
      editor::tests::CropBitmap(symbolFive.bitmap, Vector2i(18, 18), Vector2i(4, 4)),
      SolidPatch({255, 255, 255, 255}), "symbol_synthesized_use_glyph5_clipped_outside",
      editor::tests::PixelmatchIdentityParams());
}

/// A 128 by 128 host whose `#probe` text, inside `#group`, draws glyph 5 of \p fontBytes at
/// (32, 96) and 64 px, filled lime and with \p strokeAttr on the text.
SVGDocument MakeContextStrokeScene(const std::vector<std::uint8_t>& fontBytes,
                                   std::string_view strokeAttr) {
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  const std::string source =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="128" height="128">
          <defs>
            <linearGradient id="grad">
              <stop offset="0" stop-color="red"/>
              <stop offset="1" stop-color="yellow"/>
            </linearGradient>
          </defs>
          <g id="group">
            <text id="probe" x="32" y="96" font-family="ColorTest" font-size="64"
                  fill="lime" )svg" +
      std::string(strokeAttr) + R"svg(>😀</text>
          </g>
        </svg>)svg";
  auto parsed = parser::SVGParser::ParseSVG(source, warnings);
  EXPECT_THAT(parsed, NoParseError());
  SVGDocument document = std::move(parsed.result());
  css::FontFaceSource fontSource;
  fontSource.kind = css::FontFaceSource::Kind::Data;
  fontSource.payload = std::make_shared<const std::vector<std::uint8_t>>(fontBytes);
  fontSource.trusted = true;
  css::FontFace face;
  face.familyName = "ColorTest";
  face.sources.push_back(std::move(fontSource));
  HostFontManager(document.registry()).addFontFace(face);
  return document;
}

TEST(OpenTypeSvgGlyphRendererTest, RenderElementIncludesContextStrokeInkBounds) {
  // Unstroked rect is 1024x512 design units (32x16 px at 64 px / 2048 upem -> 48x24 aspect).
  // With host stroke (stroke-width 512, round joins -> +256 design units per side), the inked box
  // grows to 1536x1024 design units (48x32 px at host (32, 48)..(80, 80)).
  constexpr std::string_view kContextStrokedGlyph = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" id="glyph5">
      <rect x="256" y="-1280" width="1024" height="512" fill="context-fill"
            stroke="context-stroke" stroke-width="512" stroke-linejoin="round"/>
    </svg>)svg";
  const std::vector<std::uint8_t> fontBytes = FontWithGlyphDocument(5, kContextStrokedGlyph);

  const auto makeScene = [&](std::string_view strokeAttr) {
    return MakeContextStrokeScene(fontBytes, strokeAttr);
  };

  SVGDocument unstrokedDoc = makeScene(R"(stroke="none")");
  const std::optional<SVGElement> unstrokedProbe = unstrokedDoc.querySelector("#probe");
  ASSERT_THAT(unstrokedProbe.has_value(), testing::IsTrue());
  Renderer unstrokedRenderer;
  const RendererBitmap unstrokedCrop =
      unstrokedRenderer.renderElement(*unstrokedProbe, Vector2i(48, 32)).bitmap();
  EXPECT_THAT(unstrokedCrop.dimensions, testing::Eq(Vector2i(48, 24)));

  SVGDocument strokedDoc = makeScene(R"(stroke="blue")");
  const std::optional<SVGElement> strokedProbe = strokedDoc.querySelector("#probe");
  const std::optional<SVGElement> strokedGroup = strokedDoc.querySelector("#group");
  ASSERT_THAT(strokedProbe.has_value(), testing::IsTrue());
  ASSERT_THAT(strokedGroup.has_value(), testing::IsTrue());
  EXPECT_THAT(strokedProbe->cast<SVGTextElement>().inkBoundingBox(),
              testing::Eq(Box2d::FromXYWH(40, 56, 32, 16)));

  Renderer fullRenderer;
  fullRenderer.draw(strokedDoc);
  const RendererBitmap fullSnapshot = fullRenderer.takeSnapshot();
  ASSERT_THAT(fullSnapshot.dimensions, testing::Eq(Vector2i(128, 128)));
  const RendererBitmap expectedRegion =
      editor::tests::CropBitmap(fullSnapshot, Vector2i(32, 48), Vector2i(48, 32));

  Renderer elementRenderer;
  const RendererBitmap probeCrop =
      elementRenderer.renderElement(*strokedProbe, Vector2i(48, 32)).bitmap();
  EXPECT_THAT(probeCrop.dimensions, testing::Eq(Vector2i(48, 32)));
  editor::tests::CompareBitmapToBitmap(probeCrop, expectedRegion,
                                       "svg_glyph_render_element_context_stroke_text",
                                       editor::tests::PixelmatchIdentityParams());

  const RendererBitmap groupCrop =
      elementRenderer.renderElement(*strokedGroup, Vector2i(48, 32)).bitmap();
  EXPECT_THAT(groupCrop.dimensions, testing::Eq(Vector2i(48, 32)));
  editor::tests::CompareBitmapToBitmap(groupCrop, expectedRegion,
                                       "svg_glyph_render_element_context_stroke_group",
                                       editor::tests::PixelmatchIdentityParams());

  SVGDocument gradOnlyDoc = makeScene("stroke=\"url(#grad)\"");
  const std::optional<SVGElement> gradOnlyProbe = gradOnlyDoc.querySelector("#probe");
  ASSERT_THAT(gradOnlyProbe.has_value(), testing::IsTrue());
  Renderer gradOnlyRenderer;
  const RendererBitmap gradOnlyCrop =
      gradOnlyRenderer.renderElement(*gradOnlyProbe, Vector2i(48, 32)).bitmap();
  EXPECT_THAT(gradOnlyCrop.dimensions, testing::Eq(Vector2i(48, 24)));
  editor::tests::CompareBitmapToBitmap(gradOnlyCrop, unstrokedCrop,
                                       "svg_glyph_render_element_gradient_no_fallback",
                                       editor::tests::PixelmatchIdentityParams());

  SVGDocument gradFallbackDoc = makeScene("stroke=\"url(#grad) blue\"");
  const std::optional<SVGElement> gradFallbackProbe = gradFallbackDoc.querySelector("#probe");
  ASSERT_THAT(gradFallbackProbe.has_value(), testing::IsTrue());
  Renderer gradFallbackRenderer;
  const RendererBitmap gradFallbackCrop =
      gradFallbackRenderer.renderElement(*gradFallbackProbe, Vector2i(48, 32)).bitmap();
  EXPECT_THAT(gradFallbackCrop.dimensions, testing::Eq(Vector2i(48, 32)));
  editor::tests::CompareBitmapToBitmap(gradFallbackCrop, expectedRegion,
                                       "svg_glyph_render_element_gradient_solid_fallback",
                                       editor::tests::PixelmatchIdentityParams());
}

/// Glyphs 5 and 6 under one group clipped by a clip path that is itself clipped. Glyph 5 strokes
/// with the host's stroke, and the stroke reaches past the clip on the right.
constexpr std::string_view kContextStrokedGlyphUnderNestedClip = R"svg(
  <svg xmlns="http://www.w3.org/2000/svg">
    <defs>
      <clipPath id="inner"><rect x="0" y="-1536" width="1024" height="1024"/></clipPath>
      <clipPath id="window" clip-path="url(#inner)">
        <rect x="0" y="-2048" width="2048" height="2048"/>
      </clipPath>
    </defs>
    <g clip-path="url(#window)">
      <rect id="glyph5" x="256" y="-1280" width="1024" height="512" fill="context-fill"
            stroke="context-stroke" stroke-width="512" stroke-linejoin="round"/>
      <rect id="glyph6" x="0" y="-2048" width="2048" height="2048" fill="red"/>
    </g>
  </svg>)svg";

TEST(OpenTypeSvgGlyphRendererTest, NestedAncestorClipBoundsContextStrokeInk) {
  const std::vector<std::uint8_t> fontBytes =
      FontWithSharedGlyphRangeDocument(5, 6, kContextStrokedGlyphUnderNestedClip);
  {
    SVGDocument host = MakeHostDocument();
    Registry& registry = host.registry();
    FontManager& fontManager = HostFontManager(registry);
    const FontHandle font = fontManager.loadFontData(fontBytes, FontDataTrust::Trusted);
    ASSERT_THAT(font, testing::Ne(FontHandle()));
    // The clip is x 0..1024, y -1536..-512. The fill spans x 256..1280, y -1280..-768, and the
    // stroke adds 256 units on every side.
    EXPECT_THAT(
        ResolveOpenTypeSvgGlyphDocument(registry, fontManager, font, 5),
        testing::AllOf(
            testing::Field("eligible", &OpenTypeSvgGlyphResolution::eligible, testing::IsTrue()),
            testing::Field("inkBounds", &OpenTypeSvgGlyphResolution::inkBounds,
                           testing::Optional(Box2d::FromXYWH(256, -1280, 768, 512))),
            testing::Field("strokedInkBounds", &OpenTypeSvgGlyphResolution::strokedInkBounds,
                           testing::Optional(Box2d::FromXYWH(0, -1536, 1024, 1024)))));
  }

  // 32 design units per host pixel, from the baseline origin (32, 96).
  SVGDocument document = MakeContextStrokeScene(fontBytes, R"(stroke="blue")");
  const std::optional<SVGElement> probe = document.querySelector("#probe");
  ASSERT_THAT(probe, testing::Optional(testing::_));
  EXPECT_THAT(probe->cast<SVGTextElement>().inkBoundingBox(),
              testing::Eq(Box2d::FromXYWH(40, 56, 24, 16)));

  Renderer fullRenderer;
  fullRenderer.draw(document);
  const RendererBitmap fullSnapshot = fullRenderer.takeSnapshot();
  ASSERT_THAT(fullSnapshot.dimensions, testing::Eq(Vector2i(128, 128)));
  editor::tests::CompareBitmapToBitmap(
      editor::tests::CropBitmap(fullSnapshot, Vector2i(34, 62), Vector2i(4, 4)),
      SolidPatch({0, 0, 255, 255}), "nested_clip_context_stroke_inside",
      editor::tests::PixelmatchIdentityParams());
  editor::tests::CompareBitmapToBitmap(
      editor::tests::CropBitmap(fullSnapshot, Vector2i(66, 62), Vector2i(4, 4)),
      SolidPatch({0, 0, 0, 0}), "nested_clip_context_stroke_clipped",
      editor::tests::PixelmatchIdentityParams());

  Renderer elementRenderer;
  const RendererBitmap probeCrop = elementRenderer.renderElement(*probe, Vector2i(32, 32)).bitmap();
  EXPECT_THAT(probeCrop.dimensions, testing::Eq(Vector2i(32, 32)));
  editor::tests::CompareBitmapToBitmap(
      probeCrop, editor::tests::CropBitmap(fullSnapshot, Vector2i(32, 48), Vector2i(32, 32)),
      "nested_clip_context_stroke_render_element", editor::tests::PixelmatchIdentityParams());
}

TEST(OpenTypeSvgGlyphRendererTest, HostStrokeChangeDoesNotLeakIntoLaterDraws) {
  const std::vector<std::uint8_t> fontBytes =
      FontWithSharedGlyphRangeDocument(5, 6, kContextStrokedGlyphUnderNestedClip);
  SVGDocument document = MakeContextStrokeScene(fontBytes, R"(stroke="none")");
  std::optional<SVGElement> probe = document.querySelector("#probe");
  ASSERT_THAT(probe, testing::Optional(testing::_));
  const auto drawWithStroke = [&](std::string_view stroke) {
    probe->setAttribute("stroke", stroke);
    Renderer renderer;
    renderer.draw(document);
    return renderer.takeSnapshot();
  };
  const RendererBitmap first = drawWithStroke("none");
  const RendererBitmap stroked = drawWithStroke("blue");
  const RendererBitmap third = drawWithStroke("none");

  SVGDocument freshStrokedDocument = MakeContextStrokeScene(fontBytes, R"(stroke="blue")");
  Renderer freshRenderer;
  freshRenderer.draw(freshStrokedDocument);
  editor::tests::CompareBitmapToBitmap(stroked, freshRenderer.takeSnapshot(),
                                       "host_stroke_change_matches_fresh_host",
                                       editor::tests::PixelmatchIdentityParams());
  // Between the fill and the clip's left edge, only the stroke paints.
  editor::tests::CompareBitmapToBitmap(
      editor::tests::CropBitmap(first, Vector2i(34, 62), Vector2i(4, 4)), SolidPatch({0, 0, 0, 0}),
      "host_stroke_none_leaves_stroke_area_empty", editor::tests::PixelmatchIdentityParams());
  editor::tests::CompareBitmapToBitmap(
      editor::tests::CropBitmap(stroked, Vector2i(34, 62), Vector2i(4, 4)),
      SolidPatch({0, 0, 255, 255}), "host_stroke_blue_paints_stroke_area",
      editor::tests::PixelmatchIdentityParams());
  editor::tests::CompareBitmapToBitmap(third, first, "host_stroke_none_after_blue",
                                       editor::tests::PixelmatchIdentityParams());
}

/// A glyph 5 document whose clip path has \p outerCount rects, each clipped by a clip path of
/// \p innerCount rects, so its clip expands to `outerCount * (innerCount + 1)` records.
/// \p glyphAttributes can use that clip through one of \p definitions instead.
std::string ClipFanOutGlyph(std::size_t outerCount, std::size_t innerCount,
                            std::string_view groupAttributes = "",
                            std::string_view definitions = "",
                            std::string_view glyphAttributes = R"svg(clip-path="url(#outer)")svg") {
  std::string source = R"svg(<svg xmlns="http://www.w3.org/2000/svg"><defs>
      <clipPath id="single"><rect x="0" y="-2048" width="2048" height="2048"/></clipPath>
      <clipPath id="inner">)svg";
  for (std::size_t i = 0; i < innerCount; ++i) {
    source += R"svg(<rect x="0" y="-1024" width="1024" height="1024"/>)svg";
  }
  source += R"svg(</clipPath><clipPath id="outer">)svg";
  for (std::size_t i = 0; i < outerCount; ++i) {
    source += R"svg(<rect y="-2048" width="2048" height="2048" clip-path="url(#inner)"/>)svg";
  }
  source += "</clipPath>" + std::string(definitions) + "</defs><g " + std::string(groupAttributes);
  source += R"svg(><rect id="glyph5" x="0" y="-2048" width="2048" height="2048" )svg";
  source += glyphAttributes;
  return source + "/></g></svg>";
}

struct GlyphScanMeasurement {
  SVGDocument document;                 ///< The prepared document.
  EntityHandle glyph;                   ///< Its `#glyph5` element.
  RendererDriver::SecurityStats stats;  ///< Work of one scan of that element.
  bool unknown = false;                 ///< Whether the scan could not bound it.
};

/// Give every rendered copy of \p element a computed `display: none`.
void HideInstances(Registry& registry, Entity element) {
  PropertyRegistry properties;
  properties.display.set(Display::None, css::Specificity::Override());
  const auto hidden = std::make_shared<const components::ComputedStyle>(properties);
  for (const Entity entity : registry.view<components::RenderingInstanceComponent>()) {
    const auto* shadow = registry.try_get<components::ShadowEntityComponent>(entity);
    if ((shadow != nullptr ? shadow->lightEntity : entity) == element) {
      registry.get<components::ComputedStyleComponent>(entity).style = hidden;
    }
  }
}

/// Scan the element `#glyph5` of \p source as glyph resolution does. When given, the element
/// \p hiddenSelector names is hidden first.
GlyphScanMeasurement MeasureGlyphScan(std::string_view source,
                                      std::string_view hiddenSelector = "") {
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  auto parsed = parser::SVGParser::ParseSVG(source, warnings);
  EXPECT_THAT(parsed, NoParseError());
  GlyphScanMeasurement measured{.document = std::move(parsed.result())};
  RendererUtils::prepareDocumentForRendering(measured.document, /*verbose=*/false, warnings);
  const std::optional<SVGElement> glyph = measured.document.querySelector("#glyph5");
  if (!glyph) {
    ADD_FAILURE() << "Glyph document has no #glyph5";
    return measured;
  }
  measured.glyph = glyph->entityHandle();
  Registry& registry = measured.document.registry();
  if (!hiddenSelector.empty()) {
    const std::optional<SVGElement> hidden = measured.document.querySelector(hiddenSelector);
    if (!hidden) {
      ADD_FAILURE() << "Glyph document has no " << hiddenSelector;
      return measured;
    }
    HideInstances(registry, hidden->entityHandle().entity());
  }
  const auto* instance = measured.glyph.try_get<components::RenderingInstanceComponent>();
  if (instance == nullptr) {
    ADD_FAILURE() << "#glyph5 is not rendered";
    return measured;
  }
  const Entity last = instance->subtreeLastEntity == entt::null ? measured.glyph.entity()
                                                                : instance->subtreeLastEntity;
  std::ignore = RendererDriver::ComputeScaleInvariantRangeBounds(
      registry, measured.glyph.entity(), last, measured.unknown, &measured.stats);
  return measured;
}

auto IsEligible(bool eligible) {
  return testing::Field("eligible", &OpenTypeSvgGlyphResolution::eligible, eligible);
}

struct ClipFanOutMeasurement {
  std::size_t flattenedCount = 0;  ///< Records the glyph's clip expands to.
  std::size_t geometryBytes = 0;   ///< Bytes drawing charges to copy those records.
  std::size_t expandedCount = 0;   ///< Records expanded while measuring.
  bool unknown = false;
};

ClipFanOutMeasurement MeasureClipFanOut(std::string_view source) {
  const GlyphScanMeasurement scan = MeasureGlyphScan(source);
  const auto* clip =
      scan.glyph ? scan.glyph.try_get<components::ComputedClipPathsComponent>() : nullptr;
  if (clip == nullptr) {
    ADD_FAILURE() << "Clip fan-out glyph has no computed clip";
    return {};
  }
  ClipFanOutMeasurement measured{.flattenedCount = clip->flattenedCount(),
                                 .expandedCount = scan.stats.clipBoundsPathsExpanded,
                                 .unknown = scan.unknown};
  if (measured.flattenedCount <= RendererDriver::kMaximumClipGeometryPaths) {
    clip->forEachClipPath([&](const components::ComputedClipPathsComponent::ClipPath& path) {
      measured.geometryBytes += sizeof(ClipPathShape) + path.path->retainedBytes().value_or(0);
    });
  }
  return measured;
}

auto ClipFanOutMeasurementIs(std::size_t flattenedCount, std::size_t expandedCount, bool unknown) {
  return testing::AllOf(
      testing::Field("flattenedCount", &ClipFanOutMeasurement::flattenedCount, flattenedCount),
      testing::Field("expandedCount", &ClipFanOutMeasurement::expandedCount, expandedCount),
      testing::Field("unknown", &ClipFanOutMeasurement::unknown, unknown));
}

TEST(OpenTypeSvgGlyphRendererTest, ClipFanOutIsIneligiblePastTheDrawLimit) {
  static_assert(RendererDriver::kMaximumClipGeometryPaths == 32 * 32);
  const std::string atLimit = ClipFanOutGlyph(32, 31);
  EXPECT_THAT(MeasureClipFanOut(atLimit), ClipFanOutMeasurementIs(1024, 1024, false));
  EXPECT_THAT(
      ResolveGlyphSource(atLimit),
      testing::AllOf(
          testing::Field("eligible", &OpenTypeSvgGlyphResolution::eligible, testing::IsTrue()),
          testing::Field("inkBounds", &OpenTypeSvgGlyphResolution::inkBounds,
                         testing::Optional(Box2d::FromXYWH(0, -1024, 1024, 1024)))));

  const std::string overLimit = ClipFanOutGlyph(32, 32);
  EXPECT_THAT(MeasureClipFanOut(overLimit), ClipFanOutMeasurementIs(1056, 0, true));
  EXPECT_THAT(
      ResolveGlyphSource(overLimit),
      testing::Field("eligible", &OpenTypeSvgGlyphResolution::eligible, testing::IsFalse()));

  // The limit is on the whole glyph, as it is when drawing: one more record on an ancestor.
  EXPECT_THAT(
      ResolveGlyphSource(ClipFanOutGlyph(32, 31, R"svg(clip-path="url(#single)")svg")),
      testing::Field("eligible", &OpenTypeSvgGlyphResolution::eligible, testing::IsFalse()));
}

TEST(OpenTypeSvgGlyphRendererTest, MillionClipRecordsAreRefusedWithoutExpansion) {
  const std::string source = ClipFanOutGlyph(1000, 1000);
  EXPECT_THAT(MeasureClipFanOut(source), ClipFanOutMeasurementIs(1000u * 1001u, 0, true));
  EXPECT_THAT(
      ResolveGlyphSource(source),
      testing::Field("eligible", &OpenTypeSvgGlyphResolution::eligible, testing::IsFalse()));
}

TEST(OpenTypeSvgGlyphRendererTest, ClipGeometryPastTheDrawLimitIsIneligible) {
  // Each of the clip's shapes is clipped by one shared path of thousands of commands.
  const auto sharedPathClip = [](std::size_t count) {
    std::string source = R"svg(<svg xmlns="http://www.w3.org/2000/svg"><defs>
        <clipPath id="long"><path d="M0 0)svg";
    for (int i = 0; i < 4096; ++i) {
      source += "H1024V-1024";
    }
    source += R"svg(Z"/></clipPath><clipPath id="outer">)svg";
    for (std::size_t i = 0; i < count; ++i) {
      source += R"svg(<rect y="-2048" width="2048" height="2048" clip-path="url(#long)"/>)svg";
    }
    return source + R"svg(</clipPath></defs>
        <rect id="glyph5" y="-2048" width="2048" height="2048" clip-path="url(#outer)"/></svg>)svg";
  };
  constexpr std::size_t kMaximumBytes = RendererDriver::kClipGeometryCopyLimits.bytes;
  const std::size_t bytesPerShape = MeasureClipFanOut(sharedPathClip(1)).geometryBytes;
  ASSERT_THAT(bytesPerShape, testing::Gt(kMaximumBytes / 512));
  const std::size_t fits = kMaximumBytes / bytesPerShape;

  EXPECT_THAT(MeasureClipFanOut(sharedPathClip(fits)),
              ClipFanOutMeasurementIs(2 * fits, 2 * fits, false));
  EXPECT_THAT(ResolveGlyphSource(sharedPathClip(fits)), IsEligible(true));

  // Still fewer records than the record limit.
  ASSERT_THAT(2 * (fits + 1), testing::Le(RendererDriver::kMaximumClipGeometryPaths));
  EXPECT_THAT(MeasureClipFanOut(sharedPathClip(fits + 1)),
              ClipFanOutMeasurementIs(2 * (fits + 1), 0, true));
  EXPECT_THAT(ResolveGlyphSource(sharedPathClip(fits + 1)), IsEligible(false));
}

/// A glyph 5 document with \p levels nested masks of four rects each. Each rect is masked by the
/// next level, and those of the last level carry \p leafAttributes.
std::string NestedMaskGlyph(int levels, std::string_view leafAttributes = "",
                            std::string_view definitions = "") {
  std::string source = R"svg(<svg xmlns="http://www.w3.org/2000/svg"><defs>)svg";
  source += definitions;
  for (int level = 1; level <= levels; ++level) {
    source += "<mask id=\"mask" + std::to_string(level) + "\">";
    const std::string attributes = level == levels
                                       ? std::string(leafAttributes)
                                       : "mask=\"url(#mask" + std::to_string(level + 1) + ")\"";
    for (int i = 0; i < 4; ++i) {
      source +=
          R"svg(<rect y="-1024" width="1024" height="1024" fill="white" )svg" + attributes + "/>";
    }
    source += "</mask>";
  }
  return source + R"svg(</defs>
      <rect id="glyph5" y="-1024" width="1024" height="1024" mask="url(#mask1)"/></svg>)svg";
}

auto GlyphScanIs(testing::Matcher<std::size_t> instancesReached, bool unknown) {
  return testing::AllOf(
      testing::Field(
          "stats", &GlyphScanMeasurement::stats,
          testing::Field("boundsInstancesReached",
                         &RendererDriver::SecurityStats::boundsInstancesReached, instancesReached)),
      testing::Field("unknown", &GlyphScanMeasurement::unknown, unknown));
}

TEST(OpenTypeSvgGlyphRendererTest, NestedMasksPastTheScanLimitAreIneligible) {
  EXPECT_THAT(MeasureGlyphScan(NestedMaskGlyph(6)), GlyphScanIs(9271, false));
  EXPECT_THAT(ResolveGlyphSource(NestedMaskGlyph(6)), IsEligible(true));

  EXPECT_THAT(
      MeasureGlyphScan(NestedMaskGlyph(7)),
      GlyphScanIs(testing::Le(components::ShadowTreeResourceBudget::kMaximumGeneratedEntities),
                  true));
  EXPECT_THAT(ResolveGlyphSource(NestedMaskGlyph(7)), IsEligible(false));
}

TEST(OpenTypeSvgGlyphRendererTest, SkippedContentCountsTowardTheScanLimit) {
  std::string pattern =
      R"svg(<pattern id="tile" width="1" height="1" patternUnits="userSpaceOnUse">)svg";
  for (int i = 0; i < 64; ++i) {
    pattern += R"svg(<rect width="1" height="1"/>)svg";
  }
  pattern += "</pattern>";
  constexpr std::string_view kTiled = R"svg(style="fill: url(#tile)")svg";

  EXPECT_THAT(MeasureGlyphScan(NestedMaskGlyph(4, kTiled, pattern)), GlyphScanIs(6651, false));
  EXPECT_THAT(ResolveGlyphSource(NestedMaskGlyph(4, kTiled, pattern)), IsEligible(true));

  EXPECT_THAT(
      MeasureGlyphScan(NestedMaskGlyph(5, kTiled, pattern)),
      GlyphScanIs(testing::Le(components::ShadowTreeResourceBudget::kMaximumGeneratedEntities),
                  true));
  EXPECT_THAT(ResolveGlyphSource(NestedMaskGlyph(5, kTiled, pattern)), IsEligible(false));
}

TEST(OpenTypeSvgGlyphRendererTest, ClipPastTheLimitInsideMaskContentIsIneligible) {
  const auto maskedGlyph = [](std::size_t innerCount) {
    return ClipFanOutGlyph(32, innerCount, "",
                           R"svg(<mask id="mask"><rect y="-2048" width="2048" height="2048"
                               fill="white" clip-path="url(#outer)"/></mask>)svg",
                           R"svg(mask="url(#mask)")svg");
  };
  EXPECT_THAT(ResolveGlyphSource(maskedGlyph(31)), IsEligible(true));
  EXPECT_THAT(ResolveGlyphSource(maskedGlyph(32)), IsEligible(false));
}

TEST(OpenTypeSvgGlyphRendererTest, ObjectBoxMeasuringCountsTowardTheScanLimit) {
  // Each nested masked group measures the one path inside them all for its object box: about 32768
  // commands and points, which a scan can afford 31 times.
  const auto maskedGroups = [](int count) {
    std::string source = R"svg(<svg xmlns="http://www.w3.org/2000/svg"><defs>
        <mask id="mask"><rect y="-1024" width="1024" height="1024" fill="white"/></mask>
        </defs><g id="glyph5">)svg";
    for (int i = 0; i < count; ++i) {
      source += R"svg(<g mask="url(#mask)">)svg";
    }
    source += R"svg(<path d="M0 0)svg";
    for (int i = 0; i < 4096; ++i) {
      source += "H1V-1H0V0";
    }
    source += R"svg("/>)svg";
    for (int i = 0; i < count; ++i) {
      source += "</g>";
    }
    return source + "</g></svg>";
  };

  EXPECT_THAT(MeasureGlyphScan(maskedGroups(24)), GlyphScanIs(testing::Lt(500), false));
  EXPECT_THAT(ResolveGlyphSource(maskedGroups(24)), IsEligible(true));

  EXPECT_THAT(MeasureGlyphScan(maskedGroups(40)), GlyphScanIs(testing::Lt(500), true));
  EXPECT_THAT(ResolveGlyphSource(maskedGroups(40)), IsEligible(false));
}

TEST(OpenTypeSvgGlyphRendererTest, SkippedHiddenSubtreesCountTowardTheScanLimit) {
  // Preparation gives hidden elements no instances, so the group is hidden after it.
  std::string hiddenMask = R"svg(<mask id="hiddenMask"><g id="hidden">)svg";
  for (int i = 0; i < 64; ++i) {
    hiddenMask += R"svg(<rect width="1" height="1"/>)svg";
  }
  hiddenMask += "</g></mask>";
  constexpr std::string_view kMasked = R"svg(mask="url(#hiddenMask)")svg";

  // The last level's rects are reached 64 times, and each time skip the 64 hidden ones.
  EXPECT_THAT(MeasureGlyphScan(NestedMaskGlyph(3, kMasked, hiddenMask), "#hidden"),
              GlyphScanIs(testing::Gt(64 * 64), false));
  EXPECT_THAT(
      MeasureGlyphScan(NestedMaskGlyph(4, kMasked, hiddenMask), "#hidden"),
      GlyphScanIs(testing::Le(components::ShadowTreeResourceBudget::kMaximumGeneratedEntities),
                  true));
}

}  // namespace
}  // namespace donner::svg
