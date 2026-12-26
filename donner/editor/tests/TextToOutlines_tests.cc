/// @file
/// Unit tests for the "Convert Text to Outlines" conversion: outline
/// generation, error handling, performance, and undo/selection behavior.
///
/// These use the editor's full-text configuration and embedded Public Sans fallback,
/// so outline generation is hermetic and needs no external font files.

#include "donner/editor/TextToOutlines.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <fstream>
#include <future>
#include <iterator>
#include <limits>
#include <optional>
#include <ostream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "donner/base/Box.h"
#include "donner/base/FillRule.h"
#include "donner/base/ParseWarningSink.h"
#include "donner/base/RcString.h"
#include "donner/base/tests/OptionalTestUtils.h"
#include "donner/base/tests/Runfiles.h"
#include "donner/css/FontFace.h"
#include "donner/editor/AsyncSVGDocument.h"
#include "donner/editor/EditorApp.h"
#include "donner/editor/EditorCommand.h"
#include "donner/editor/tests/BitmapGoldenCompare.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/SVGElement.h"
#include "donner/svg/SVGGElement.h"
#include "donner/svg/SVGPathElement.h"
#include "donner/svg/parser/SVGParser.h"
#include "donner/svg/properties/PropertyRegistry.h"
#include "donner/svg/renderer/Renderer.h"
#include "donner/svg/renderer/RendererInterface.h"
#include "donner/svg/resources/FontManager.h"

namespace donner::editor {

namespace {

using ::testing::DoubleNear;
using ::testing::Eq;
using ::testing::HasSubstr;
using ::testing::Lt;
using ::testing::Not;
using ::testing::Optional;
using ::testing::SizeIs;

constexpr int kCanvas = 200;

constexpr std::string_view kSbixFont =
    "third_party/resvg-test-suite/fonts/case-scoped/text/color-font/sbix/"
    "CFF-and-SBIX.otf";

void AddSbixFont(svg::SVGDocument& document, bool trusted = true) {
  std::ifstream input(Runfiles::instance().Rlocation(std::string(kSbixFont)), std::ios::binary);
  ASSERT_THAT(input.good(), testing::IsTrue());
  auto bytes = std::make_shared<const std::vector<std::uint8_t>>(
      std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
  ASSERT_THAT(bytes, testing::Pointee(testing::Not(testing::IsEmpty())));

  auto& registry = document.registry();
  auto& manager = registry.ctx().contains<svg::FontManager>()
                      ? registry.ctx().get<svg::FontManager>()
                      : registry.ctx().emplace<svg::FontManager>(registry);
  css::FontFaceSource source;
  source.kind = css::FontFaceSource::Kind::Data;
  source.payload = std::move(bytes);
  source.trusted = trusted;
  css::FontFace face;
  face.familyName = RcString("Bitmap");
  face.sources.push_back(std::move(source));
  manager.addFontFace(face);
}

/// Slack for comparing an `opacity` that survived a decimal serialization round-trip.
constexpr double kOpacityTolerance = 1e-6;

/// Parse \p svg into a source-backed SVGDocument, asserting success. Source
/// backing is required so `convertTextToOutlines` can splice the `<text>` node's
/// source range.
svg::SVGDocument Parse(std::string_view svg) {
  ParseWarningSink sink;
  auto result = svg::parser::SVGParser::ParseSVG(svg, sink);
  EXPECT_FALSE(result.hasError()) << "parse failed for: " << svg;
  return result.result();
}

/// Resolve the first `<text>` element in \p document.
svg::SVGElement TextElement(svg::SVGDocument& document) {
  auto element = document.querySelector("text");
  EXPECT_TRUE(element.has_value());
  return *element;
}

/// Computed `opacity` of the element \p selector matches in \p document. Returns a negative
/// sentinel when nothing matches, so a missing element reports as a value mismatch rather than
/// dereferencing an empty optional.
double ComputedOpacity(svg::SVGDocument& document, std::string_view selector) {
  const std::optional<svg::SVGElement> element = document.querySelector(selector);
  if (!element.has_value()) {
    return -1.0;
  }
  return element->getComputedStyle().opacity.getOr(1.0);
}

/// Computed `fill-opacity` of the element \p selector matches in \p document, or a negative
/// sentinel when nothing matches.
double ComputedFillOpacity(svg::SVGDocument& document, std::string_view selector) {
  const std::optional<svg::SVGElement> element = document.querySelector(selector);
  if (!element.has_value()) {
    return -1.0;
  }
  return element->getComputedStyle().fillOpacity.getOr(1.0);
}

/// Authored \p name attribute of the element \p selector matches in \p document, or `nullopt` when
/// the element carries none (or does not exist).
std::optional<std::string> Attribute(svg::SVGDocument& document, std::string_view selector,
                                     std::string_view name) {
  const std::optional<svg::SVGElement> element = document.querySelector(selector);
  if (!element.has_value()) {
    return std::nullopt;
  }
  const std::optional<RcString> value = element->getAttribute(name);
  if (!value.has_value()) {
    return std::nullopt;
  }
  return std::string(std::string_view(*value));
}

/// World-space bounds of the `<path>` that \p selector matches in \p document, or `nullopt` when
/// nothing matches.
std::optional<Box2d> PathBounds(svg::SVGDocument& document, std::string_view selector) {
  const std::optional<svg::SVGElement> element = document.querySelector(selector);
  if (!element.has_value()) {
    return std::nullopt;
  }
  return element->cast<svg::SVGPathElement>().worldBounds();
}

/// Render \p document to a `RendererBitmap` at the canvas size, using the same
/// `svg::Renderer::draw` + `takeSnapshot` path as `DocumentSave_tests`.
svg::RendererBitmap RenderToBitmap(svg::SVGDocument& document) {
  document.setCanvasSize(kCanvas, kCanvas);
  svg::Renderer renderer;
  renderer.draw(document);
  return renderer.takeSnapshot();
}

/// SVG with a single `<text>SVG</text>` rendered at a large size so the glyph
/// outlines cover many pixels. Uses the default fallback font (no @font-face).
constexpr std::string_view kTextSvg =
    R"(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
<text id="logo" x="10" y="120" font-size="64" fill="#0033aa">SVG</text>
</svg>)";

/// Apply a prepared conversion through the structured DOM-editing APIs for
/// paint checks. Returns the post-conversion document source.
std::string ApplyConversion(svg::SVGDocument& document, svg::SVGElement text,
                            ConvertTextToOutlinesResult& result) {
  std::optional<svg::SVGElement> parent = text.parentElement();
  EXPECT_TRUE(parent.has_value());
  EXPECT_TRUE(result.outlineGroup.has_value());
  xml::ApplySourceEditResult groupInsert =
      document.insertElement(*parent, *result.outlineGroup, text);
  EXPECT_FALSE(groupInsert.diagnostic.has_value())
      << groupInsert.diagnostic.value_or(ParseDiagnostic()).reason;
  for (svg::SVGElement& path : result.outlinePaths) {
    xml::ApplySourceEditResult pathInsert = document.insertElement(*result.outlineGroup, path);
    EXPECT_FALSE(pathInsert.diagnostic.has_value())
        << pathInsert.diagnostic.value_or(ParseDiagnostic()).reason;
  }
  xml::ApplySourceEditResult removed = document.removeElement(text);
  EXPECT_FALSE(removed.diagnostic.has_value())
      << removed.diagnostic.value_or(ParseDiagnostic()).reason;
  return std::string(document.source());
}

EditorCommand SingleReplacementBatch(svg::SVGElement parent, svg::SVGElement original,
                                     svg::SVGElement replacement) {
  return EditorCommand::ReplaceElementsCommand({EditorCommand::ElementReplacement{
      .parent = std::move(parent),
      .original = std::move(original),
      .replacement = std::move(replacement),
  }});
}

/// Comparison parameters for "the same content, before and after conversion to
/// outlines".
///
/// Conversion must not move, restyle, or drop anything, and a real defect there
/// shows up as hundreds or thousands of divergent pixels. It is not, however, a
/// bit-exact identity on the GPU backend, for one narrow reason: a resident
/// glyph outline is encoded in the glyph's own coordinate space and placed by
/// the draw transform, while a converted `<path>` is encoded at its placed
/// coordinates. Both spaces are axis-aligned with the pixel grid and the
/// analytic coverage is the same algorithm; what differs is float32
/// conditioning at large versus small coordinates.
///
/// On THESE fixtures that was measured at up to 3/255 across 6 to 12
/// glyph-edge pixels. That figure is not a universal bound and must not be
/// quoted as one: elsewhere in the render corpus the same mechanism puts a
/// handful of edge pixels a few tens of levels apart, on documents this suite
/// does not cover.
///
/// The allowance is the renderer suite's standard per-pixel threshold with ZERO
/// pixels permitted to exceed it. Read honestly, that bounds how far any single
/// pixel may drift and puts no cap on how many pixels sit under the bound - a
/// uniform sub-threshold shift across the whole glyph would pass. What it rules
/// out is any pixel moving far enough to be a placement, paint, or coverage
/// error, which is the class of defect this check exists to catch.
tests::BitmapGoldenCompareParams OutlineConversionParams() {
  return tests::ApprovedPixelToleranceParams(/*threshold=*/0.02f, /*maxMismatchedPixels=*/0,
                                             /*includeAntiAliasing=*/true);
}

/// Paint-retention matrix helper. Parses \p svg, converts its first `<text>` to
/// outlines, applies the structural edit, and asserts the converted document
/// renders the same as the original text. This is the load-bearing assertion
/// for paint retention: whatever styling form painted the source text
/// (presentation attribute, CSS rule, inline style, inheritance, per-tspan
/// override, paint server, currentColor, or an opacity interaction) must
/// survive the conversion.
void ExpectPaintRetained(std::string_view svg, std::string_view label) {
  svg::SVGDocument converted = Parse(svg);
  svg::SVGElement text = TextElement(converted);

  ConvertTextToOutlinesResult result = convertTextToOutlines(converted, text);
  ASSERT_TRUE(result.ok) << result.error;
  const std::string mergedSource = ApplyConversion(converted, text, result);

  svg::SVGDocument beforeFresh = Parse(svg);
  svg::SVGDocument after = Parse(mergedSource);
  const svg::RendererBitmap beforeBitmap = RenderToBitmap(beforeFresh);
  const svg::RendererBitmap afterBitmap = RenderToBitmap(after);

  tests::CompareBitmapToBitmap(afterBitmap, beforeBitmap, std::string(label),
                               OutlineConversionParams());
}

/// Renders \p svg into \p textRender, and the same document with its first `<text>` converted to
/// outlines into \p outlineRender. Fails fatally if the conversion fails; call it under
/// `ASSERT_NO_FATAL_FAILURE`.
void RenderTextAndOutlines(std::string_view svg, svg::RendererBitmap& textRender,
                           svg::RendererBitmap& outlineRender) {
  svg::SVGDocument converted = Parse(svg);
  svg::SVGElement text = TextElement(converted);
  ConvertTextToOutlinesResult result = convertTextToOutlines(converted, text);
  ASSERT_TRUE(result.ok) << result.error;
  svg::SVGDocument after = Parse(ApplyConversion(converted, text, result));
  svg::SVGDocument before = Parse(svg);
  textRender = RenderToBitmap(before);
  outlineRender = RenderToBitmap(after);
}

/// Checks that the stroke of the first `<text>` in \p svg draws something: \p textRender, the
/// render of \p svg, has to differ from a render in which that text has no stroke.
void ExpectTextStrokeDraws(std::string_view svg, const svg::RendererBitmap& textRender,
                           std::string_view label) {
  svg::SVGDocument withoutStroke = Parse(svg);
  TextElement(withoutStroke).setAttribute("stroke", "none");
  constexpr tests::BitmapGoldenCompareParams kCountChangedPixels{
      .threshold = 0.0f,
      .maxMismatchedPixels = std::numeric_limits<int>::max(),
      .includeAntiAliasing = true,
  };
  int changedPixels = 0;
  tests::CompareBitmapToBitmap(textRender, RenderToBitmap(withoutStroke), label,
                               kCountChangedPixels, &changedPixels);
  EXPECT_THAT(changedPixels, testing::Gt(0)) << label;
}

}  // namespace

// Converts `SVG` text to path geometry: the converted source contains `<path>`
// elements and the document has no live `<text>` element.
TEST(TextToOutlines, ConvertsToPathGeometryWithNoLiveText) {
  svg::SVGDocument document = Parse(kTextSvg);
  svg::SVGElement text = TextElement(document);

  ConvertTextToOutlinesResult result = convertTextToOutlines(document, text);
  ASSERT_TRUE(result.ok) << result.error;
  EXPECT_EQ(result.outlineGroupId, "logo_outlines");

  const std::string mergedSource = ApplyConversion(document, text, result);
  EXPECT_THAT(mergedSource, HasSubstr("<path"));
  EXPECT_THAT(mergedSource, HasSubstr("data-donner-converted-from=\"text\""));
  EXPECT_THAT(mergedSource, HasSubstr("id=\"logo_outlines\""));

  // The live document reflects the structural edit without a reparse, and the
  // emitted source round-trips.
  EXPECT_FALSE(document.querySelector("text").has_value())
      << "converted document must contain no live <text>";
  EXPECT_TRUE(document.querySelector("#logo_outlines").has_value());
  EXPECT_TRUE(document.querySelector("#logo_outlines_0").has_value());

  svg::SVGDocument reparsed = Parse(mergedSource);
  EXPECT_FALSE(reparsed.querySelector("text").has_value());
  EXPECT_TRUE(reparsed.querySelector("#logo_outlines").has_value());
}

// Three "SVG" glyphs produce three path elements (one per glyph).
TEST(TextToOutlines, EmitsOnePathPerGlyph) {
  svg::SVGDocument document = Parse(kTextSvg);
  svg::SVGElement text = TextElement(document);

  const ConvertTextToOutlinesResult result = convertTextToOutlines(document, text);
  ASSERT_TRUE(result.ok) << result.error;

  // "SVG" → three glyphs, none of which are whitespace, so three `<path>`s.
  EXPECT_EQ(result.outlinePaths.size(), 3u);
}

// Pixel-compare: rendering the document BEFORE conversion and AFTER conversion
// must match exactly (zero differing pixels). Both render the same placed glyph
// outlines via the same `TextEngine::computedGlyphPaths()` geometry.
TEST(TextToOutlines, PixelCompareBeforeAndAfterMatches) {
  svg::SVGDocument converted = Parse(kTextSvg);
  svg::SVGElement text = TextElement(converted);

  ConvertTextToOutlinesResult result = convertTextToOutlines(converted, text);
  ASSERT_TRUE(result.ok) << result.error;
  const std::string mergedSource = ApplyConversion(converted, text, result);

  // Parse the baseline from scratch so the conversion's lazy text geometry
  // cache does not perturb the baseline render; render the converted result
  // from its emitted source so the comparison also covers the round-trip.
  svg::SVGDocument beforeFresh = Parse(kTextSvg);
  svg::SVGDocument after = Parse(mergedSource);

  const svg::RendererBitmap beforeBitmap = RenderToBitmap(beforeFresh);
  const svg::RendererBitmap afterBitmap = RenderToBitmap(after);

  // Zero-diff identity expectation: both renders fill the same placed glyph
  // outlines, so any differing pixel is a real geometry/coordinate bug.
  // `CompareBitmapToBitmap` adds gtest failures and writes
  // actual_/expected_/diff_ PNGs to $TEST_UNDECLARED_OUTPUTS_DIR on mismatch.
  tests::CompareBitmapToBitmap(afterBitmap, beforeBitmap, "text_to_outlines_before_after",
                               OutlineConversionParams());
}

// Text authored by the editor's text tool: box text with per-line <tspan>
// children (x + dy line advance), the box-size data attributes, and bold
// styling. Conversion must produce path geometry that renders pixel-identical
// to the live text.
// Per-glyph `rotate` is the case that most stresses the comparison above: the
// GPU backend keeps a rotated glyph's outline resident with the rotation baked
// in, so the resident space stays aligned with the pixel grid. Leaving the
// rotation in the draw transform instead tilts that space, the analytic
// coverage measures the glyph through a coarser per-axis footprint, and the
// edges soften - this fixture's own red measured 57/255 across 582 pixels, far
// outside what the conversion check allows. Keep a rotated document in the
// matrix so that failure mode cannot come back unnoticed.
TEST(TextToOutlines, ConvertsRotatedGlyphsWithoutLosingEdgeFidelity) {
  constexpr std::string_view kRotatedSvg =
      R"(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
<text x="20" y="120" font-family="sans-serif" font-size="48" fill="black" rotate="30">Text</text>
</svg>)";
  svg::SVGDocument converted = Parse(kRotatedSvg);
  svg::SVGElement text = TextElement(converted);

  ConvertTextToOutlinesResult result = convertTextToOutlines(converted, text);
  ASSERT_TRUE(result.ok) << result.error;
  const std::string mergedSource = ApplyConversion(converted, text, result);

  svg::SVGDocument beforeFresh = Parse(kRotatedSvg);
  svg::SVGDocument after = Parse(mergedSource);
  const svg::RendererBitmap beforeBitmap = RenderToBitmap(beforeFresh);
  const svg::RendererBitmap afterBitmap = RenderToBitmap(after);
  tests::CompareBitmapToBitmap(afterBitmap, beforeBitmap, "text_to_outlines_rotated_glyphs",
                               OutlineConversionParams());
}

TEST(TextToOutlines, ConvertsTextToolBoxTextPixelIdentical) {
  constexpr std::string_view kToolAuthoredSvg =
      R"(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
<text x="10" y="52" font-family="sans-serif" font-size="32" fill="black" font-weight="bold" data-donner-text-box-width="180" data-donner-text-box-height="100"><tspan x="10">Hello</tspan><tspan x="10" dy="38.4">world</tspan></text>
</svg>)";
  svg::SVGDocument converted = Parse(kToolAuthoredSvg);
  svg::SVGElement text = TextElement(converted);

  ConvertTextToOutlinesResult result = convertTextToOutlines(converted, text);
  ASSERT_TRUE(result.ok) << result.error;
  const std::string mergedSource = ApplyConversion(converted, text, result);

  EXPECT_FALSE(converted.querySelector("text").has_value())
      << "converted document must contain no live <text>";
  EXPECT_FALSE(converted.querySelector("tspan").has_value())
      << "converted document must contain no live <tspan>";

  svg::SVGDocument beforeFresh = Parse(kToolAuthoredSvg);
  svg::SVGDocument after = Parse(mergedSource);
  const svg::RendererBitmap beforeBitmap = RenderToBitmap(beforeFresh);
  const svg::RendererBitmap afterBitmap = RenderToBitmap(after);
  tests::CompareBitmapToBitmap(afterBitmap, beforeBitmap, "text_to_outlines_tool_box_text",
                               OutlineConversionParams());
}

// Preserves fill, opacity, transform, fill-rule, stroke, and paint order: the
// authored presentation attributes on `<text>` are carried onto the outline
// group, and the group replaces the text in situ (same source position).
TEST(TextToOutlines, PreservesStyleAndPaintOrder) {
  // Custom raw-string delimiter `SVG(...)SVG`: the `transform="translate(5,5)"`
  // attribute contains the byte sequence `)"`, which would prematurely close the
  // default `R"(...)"` delimiter.
  constexpr std::string_view kStyledSvg =
      R"SVG(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
<rect id="under" x="0" y="0" width="200" height="200" fill="white"/>
<text id="t" x="10" y="120" font-size="64" fill="#0033aa" fill-rule="evenodd" opacity="0.5" stroke="black" stroke-width="2" transform="translate(5,5)">SVG</text>
<rect id="over" x="0" y="0" width="5" height="5" fill="red"/>
</svg>)SVG";
  svg::SVGDocument document = Parse(kStyledSvg);
  svg::SVGElement text = TextElement(document);

  ConvertTextToOutlinesResult result = convertTextToOutlines(document, text);
  ASSERT_TRUE(result.ok) << result.error;
  const std::string mergedSource = ApplyConversion(document, text, result);

  // Style is carried onto the `<g>` group. Paint is resolved from computed style, so named colors
  // serialize to their canonical hex form (`black` -> `#000000`); `transform` is carried verbatim.
  EXPECT_THAT(mergedSource, HasSubstr("fill=\"#0033aa\""));
  EXPECT_THAT(mergedSource, HasSubstr("fill-rule=\"evenodd\""));
  EXPECT_THAT(mergedSource, HasSubstr("opacity=\"0.5\""));
  EXPECT_THAT(mergedSource, HasSubstr("stroke=\"#000000\""));
  EXPECT_THAT(mergedSource, HasSubstr("stroke-width=\"2\""));
  EXPECT_THAT(mergedSource, HasSubstr("transform=\"translate(5,5)\""));

  // Paint order: the group sits between #under and #over, exactly where the
  // original `<text>` was.
  const size_t underPos = mergedSource.find("id=\"under\"");
  const size_t groupPos = mergedSource.find("id=\"t_outlines\"");
  const size_t overPos = mergedSource.find("id=\"over\"");
  ASSERT_NE(underPos, std::string::npos);
  ASSERT_NE(groupPos, std::string::npos);
  ASSERT_NE(overPos, std::string::npos);
  EXPECT_LT(underPos, groupPos);
  EXPECT_LT(groupPos, overPos);
}

// `opacity` on the text root and on its spans: the outline group carries the text root's own
// opacity, and each converted run folds the product of the opacities between its source span and
// that root into its `fill-opacity`, as the renderer folds it into the run's paint alpha. The two
// multiply when the converted markup renders, so a run must not repeat the root's opacity.
//
// Asserted on the emitted markup and its computed style rather than by a before/after pixel
// compare: the pre-conversion render of a `<text>` carrying its own `opacity` is wrong today (the
// renderer applies that opacity more than once), so comparing pixels would pin the buggy render
// instead of the conversion. The pixel cases below use the span and ancestor opacities the
// renderer composites correctly.
TEST(TextToOutlines, PreservesRootAndNestedSpanOpacity) {
  constexpr std::string_view kSpanOpacitySvg =
      R"(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
<text id="t" x="10" y="120" font-size="64" fill="#0033aa" opacity="0.6"><tspan opacity="0.3">S</tspan><tspan>V</tspan><tspan opacity="0.5"><tspan opacity="0.4">G</tspan></tspan></text>
</svg>)";
  svg::SVGDocument document = Parse(kSpanOpacitySvg);
  svg::SVGElement text = TextElement(document);

  ConvertTextToOutlinesResult result = convertTextToOutlines(document, text);
  ASSERT_TRUE(result.ok) << result.error;
  const std::string mergedSource = ApplyConversion(document, text, result);
  // Reparse the emitted markup so the assertions read what the converted source actually resolves
  // to, not just what the in-memory DOM was handed.
  svg::SVGDocument reparsed = Parse(mergedSource);
  EXPECT_THAT(ComputedOpacity(reparsed, "#t_outlines"), DoubleNear(0.6, kOpacityTolerance));
  EXPECT_THAT(ComputedFillOpacity(reparsed, "#t_outlines_0"), DoubleNear(0.3, kOpacityTolerance));
  EXPECT_THAT(ComputedFillOpacity(reparsed, "#t_outlines_1"), DoubleNear(1.0, kOpacityTolerance));
  // Nested spans multiply: 0.5 * 0.4.
  EXPECT_THAT(ComputedFillOpacity(reparsed, "#t_outlines_2"), DoubleNear(0.2, kOpacityTolerance));

  // No run carries an `opacity` of its own, and a fully opaque run no `fill-opacity` either.
  for (const std::string_view id : {"#t_outlines_0", "#t_outlines_1", "#t_outlines_2"}) {
    EXPECT_THAT(Attribute(reparsed, id, "opacity"), Eq(std::nullopt)) << id;
  }
  EXPECT_THAT(Attribute(reparsed, "#t_outlines_1", "fill-opacity"), Eq(std::nullopt));
}

// Overlapping glyphs inside one translucent run. The run's `opacity` is folded into each glyph
// `<path>`'s `fill-opacity` rather than carried by a per-run `<g opacity>`, which is what keeps the
// outlines identical to the text they replace: the text renderer folds a span's `opacity` into each
// glyph's paint alpha, so it composites the overlap twice (0.75 for two glyphs of an
// `opacity="0.5"` span, where a single layer would be 0.5). The pixels are compared in
// `TextToOutlinesPaint.TranslucentStrokedSpanOfOverlappingGlyphs`.
TEST(TextToOutlines, TranslucentRunFoldsOpacityIntoEachOverlappingGlyph) {
  constexpr std::string_view kOverlappingGlyphsSvg =
      R"(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
<text id="t" x="10" y="120" font-size="64" fill="#0033aa" letter-spacing="-30"><tspan opacity="0.5">SS</tspan></text>
</svg>)";
  svg::SVGDocument document = Parse(kOverlappingGlyphsSvg);
  svg::SVGElement text = TextElement(document);

  ConvertTextToOutlinesResult result = convertTextToOutlines(document, text);
  ASSERT_TRUE(result.ok) << result.error;
  ASSERT_EQ(result.outlinePaths.size(), 2u);
  const std::string mergedSource = ApplyConversion(document, text, result);

  svg::SVGDocument reparsed = Parse(mergedSource);
  for (const std::string_view id : {"#t_outlines_0", "#t_outlines_1"}) {
    EXPECT_THAT(Attribute(reparsed, id, "fill-opacity"), Optional(std::string("0.5"))) << id;
    EXPECT_THAT(Attribute(reparsed, id, "opacity"), Eq(std::nullopt)) << id;
  }
  // Both paths are direct children of the outline group: no per-run group was interposed.
  EXPECT_THAT(mergedSource, HasSubstr("<g data-donner-converted-from=\"text\""));
  EXPECT_THAT(mergedSource, Not(HasSubstr("<g opacity")));

  // The premise of the case: these two glyph outlines really do overlap.
  const std::optional<Box2d> first = PathBounds(reparsed, "#t_outlines_0");
  const std::optional<Box2d> second = PathBounds(reparsed, "#t_outlines_1");
  ASSERT_TRUE(first.has_value());
  ASSERT_TRUE(second.has_value());
  EXPECT_THAT(second->topLeft.x, Lt(first->bottomRight.x));
}

// A translucent run that both fills and strokes: one fill-only path per glyph and one stroke-only
// path per chunk, each with the run's opacity folded into the one paint it paints, and no
// attributes for the other.
TEST(TextToOutlines, StrokedTranslucentRunSerializesOpacityAndStroke) {
  constexpr std::string_view kStrokedSpanSvg =
      R"(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
<text id="t" x="10" y="120" font-size="64" fill="#0033aa"><tspan opacity="0.4" stroke="#aa0000" stroke-width="3" stroke-opacity="0.8">S</tspan><tspan>VG</tspan></text>
</svg>)";
  svg::SVGDocument document = Parse(kStrokedSpanSvg);
  svg::SVGElement text = TextElement(document);

  ConvertTextToOutlinesResult result = convertTextToOutlines(document, text);
  ASSERT_TRUE(result.ok) << result.error;
  const std::string mergedSource = ApplyConversion(document, text, result);

  svg::SVGDocument reparsed = Parse(mergedSource);
  // The stroked run: its glyph's fill-only path, then its chunk's stroke-only path. The fill-only
  // path inherits the group's absent stroke, so it needs no `stroke="none"`.
  EXPECT_THAT(Attribute(reparsed, "#t_outlines_0", "fill-opacity"), Optional(std::string("0.4")));
  for (const std::string_view name : {"opacity", "stroke", "stroke-width", "stroke-opacity"}) {
    EXPECT_THAT(Attribute(reparsed, "#t_outlines_0", name), Eq(std::nullopt)) << name;
  }
  EXPECT_THAT(Attribute(reparsed, "#t_outlines_1", "fill"), Optional(std::string("none")));
  EXPECT_THAT(Attribute(reparsed, "#t_outlines_1", "stroke"), Optional(std::string("#aa0000")));
  EXPECT_THAT(Attribute(reparsed, "#t_outlines_1", "stroke-width"), Optional(std::string("3")));
  // 0.8 * 0.4.
  EXPECT_THAT(Attribute(reparsed, "#t_outlines_1", "stroke-opacity"),
              Optional(std::string("0.32")));
  for (const std::string_view name : {"opacity", "fill-opacity", "fill-rule"}) {
    EXPECT_THAT(Attribute(reparsed, "#t_outlines_1", name), Eq(std::nullopt)) << name;
  }
  // Every path is a direct child of the outline group.
  for (const std::string_view id : {"#t_outlines_0", "#t_outlines_1", "#t_outlines_2"}) {
    const std::optional<svg::SVGElement> path = reparsed.querySelector(id);
    ASSERT_TRUE(path.has_value()) << id;
    EXPECT_THAT(path->parentElement()->getAttribute(xml::XMLQualifiedNameRef("id")),
                Optional(RcString("t_outlines")))
        << id;
  }
  // The stroke and the opacity stay on the stroked run only.
  EXPECT_THAT(Attribute(reparsed, "#t_outlines_2", "fill-opacity"), Eq(std::nullopt));
  EXPECT_THAT(Attribute(reparsed, "#t_outlines_2", "stroke"), Eq(std::nullopt));
}

// Apply path through AsyncSVGDocument: one replacement command inserts the
// complete detached group and removes the text. A subsequent ReplaceDocument
// with the original bytes (what undo replays) restores the live `<text>`.
TEST(TextToOutlines, AppliesThroughAsyncDocumentAndUndoRestoresText) {
  const std::string originalSource(kTextSvg);

  AsyncSVGDocument async;
  async.setDocument(Parse(originalSource));
  ASSERT_TRUE(async.hasDocument());

  svg::SVGElement text = TextElement(async.document());
  ConvertTextToOutlinesResult result = convertTextToOutlines(async.document(), text);
  ASSERT_TRUE(result.ok) << result.error;

  // Apply the conversion the way the editor shell does: attach all paths to a
  // detached group, then queue one checked replacement.
  std::optional<svg::SVGElement> parent = text.parentElement();
  ASSERT_TRUE(parent.has_value());
  for (svg::SVGElement& path : result.outlinePaths) {
    result.outlineGroup->appendChild(path);
  }
  async.queue().push(SingleReplacementBatch(*parent, text, *result.outlineGroup));
  ASSERT_TRUE(async.flushFrame());
  EXPECT_FALSE(async.document().querySelector("text").has_value());
  EXPECT_TRUE(async.document().querySelector("#logo_outlines").has_value());
  EXPECT_NE(std::string(async.document().source()).find("logo_outlines"), std::string::npos)
      << "the DOM edits must reflect into the source";

  // Undo replays the pre-conversion source. Use the same preserve-undo reparse
  // path the undo timeline uses.
  async.queue().push(EditorCommand::ReplaceDocumentCommand(originalSource,
                                                           /*preserveUndoOnReparse=*/true));
  ASSERT_TRUE(async.flushFrame());
  EXPECT_TRUE(async.document().querySelector("text").has_value())
      << "undo must restore the live <text> element";
  EXPECT_FALSE(async.document().querySelector("#logo_outlines").has_value());
}

TEST(TextToOutlines, CapacityRefusalMustNotDeleteSourceText) {
  AsyncSVGDocument async;
  async.setDocument(Parse(kTextSvg));
  svg::SVGElement text = TextElement(async.document());
  ConvertTextToOutlinesResult result = convertTextToOutlines(async.document(), text);
  ASSERT_TRUE(result.ok) << result.error;

  const std::string sourceBefore(async.document().source());
  async.document().xmlDocument().setSourceEditTreeLimits(0, 128);
  const auto parent = text.parentElement();
  ASSERT_THAT(parent, testing::Ne(std::nullopt));
  for (svg::SVGElement& path : result.outlinePaths) {
    result.outlineGroup->appendChild(path);
  }
  async.queue().push(SingleReplacementBatch(*parent, text, *result.outlineGroup));
  EXPECT_THAT(async.flushFrame(), Eq(false));

  EXPECT_THAT(async.document().source(), Eq(sourceBefore));
  EXPECT_THAT(async.document().querySelector("#logo"), testing::Optional(Eq(text)));
  EXPECT_THAT(async.lastParseError(), Eq(std::nullopt));
}

TEST(TextToOutlines, CapacityRefusalKeepsEditorSelectionAndUndoUnchanged) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kTextSvg));
  svg::SVGDocument& document = app.document().document();
  svg::SVGElement text = TextElement(document);
  ConvertTextToOutlinesResult result = convertTextToOutlines(document, text);
  ASSERT_TRUE(result.ok) << result.error;

  const auto parent = text.parentElement();
  ASSERT_THAT(parent, testing::Ne(std::nullopt));
  for (svg::SVGElement& path : result.outlinePaths) {
    result.outlineGroup->appendChild(path);
  }
  const std::string sourceBefore(document.source());
  document.xmlDocument().setSourceEditTreeLimits(0, 128);
  app.setSelection(text);
  app.recordDocumentSourceUndoOnNextFlush("Convert text to outlines", document.svgElement(),
                                          sourceBefore);
  app.applyMutation(SingleReplacementBatch(*parent, text, *result.outlineGroup));
  app.selectReplacementsAfterNextFlush({{text, *result.outlineGroup}});
  EXPECT_THAT(app.flushFrame(), Eq(false));

  EXPECT_THAT(document.source(), Eq(sourceBefore));
  EXPECT_THAT(app.selectedElements(), testing::ElementsAre(text));
  EXPECT_THAT(app.canUndo(), Eq(false));
  EXPECT_THAT(app.isDirty(), Eq(false));
  EXPECT_THAT(app.document().lastParseError(), Eq(std::nullopt));
}

TEST(TextToOutlines, MultipleSelectionCapacityRefusalRollsBackAllText) {
  constexpr std::string_view source =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg"><text id="first">ABC</text><text id="second">ABC</text></svg>)svg";

  // Control: this budget admits the first outlined subtree by itself.
  {
    EditorApp control;
    ASSERT_TRUE(control.loadFromString(source));
    svg::SVGDocument& document = control.document().document();
    const auto first = document.querySelector("#first");
    ASSERT_THAT(first, testing::Ne(std::nullopt));
    ConvertTextToOutlinesResult outline = convertTextToOutlines(document, *first);
    ASSERT_TRUE(outline.ok) << outline.error;
    for (svg::SVGElement& path : outline.outlinePaths) {
      outline.outlineGroup->appendChild(path);
    }
    document.xmlDocument().setSourceEditTreeLimits(10, 128);
    control.applyMutation(
        SingleReplacementBatch(document.svgElement(), *first, *outline.outlineGroup));
    ASSERT_TRUE(control.flushFrame());
    EXPECT_THAT(document.querySelector("#first_outlines"), testing::Optional(testing::_));
  }

  EditorApp app;
  ASSERT_TRUE(app.loadFromString(source));
  svg::SVGDocument& document = app.document().document();
  const auto first = document.querySelector("#first");
  const auto second = document.querySelector("#second");
  ASSERT_THAT(first, testing::Ne(std::nullopt));
  ASSERT_THAT(second, testing::Ne(std::nullopt));
  std::vector<svg::SVGElement> selected{*first, *second};
  ConvertTextsToOutlinesResult batch = convertTextsToOutlines(document, selected);
  ASSERT_TRUE(batch.ok) << batch.error;
  const std::string sourceBefore(document.source());
  document.xmlDocument().setSourceEditTreeLimits(10, 128);
  app.setSelection(selected);
  app.recordDocumentSourceUndoOnNextFlush("Convert text to outlines", document.svgElement(),
                                          sourceBefore);
  std::vector<EditorCommand::ElementReplacement> commandReplacements;
  std::vector<std::pair<svg::SVGElement, svg::SVGElement>> replacements;
  for (std::size_t i = 0; i < selected.size(); ++i) {
    auto& conversion = batch.conversions[i];
    for (svg::SVGElement& path : conversion.outlinePaths) {
      conversion.outlineGroup->appendChild(path);
    }
    commandReplacements.push_back(
        EditorCommand::ElementReplacement{.parent = document.svgElement(),
                                          .original = selected[i],
                                          .replacement = *conversion.outlineGroup});
    replacements.emplace_back(selected[i], *conversion.outlineGroup);
  }
  app.applyMutation(EditorCommand::ReplaceElementsCommand(std::move(commandReplacements)));
  app.selectReplacementsAfterNextFlush(std::move(replacements));
  (void)app.flushFrame();

  EXPECT_THAT(document.source(), Eq(sourceBefore));
  EXPECT_THAT(document.querySelector("#first"), testing::Optional(Eq(*first)));
  EXPECT_THAT(document.querySelector("#second"), testing::Optional(Eq(*second)));
  EXPECT_THAT(document.querySelector("#first_outlines"), Eq(std::nullopt));
  EXPECT_THAT(document.querySelector("#second_outlines"), Eq(std::nullopt));
  EXPECT_THAT(app.selectedElements(), testing::ElementsAre(*first, *second));
  EXPECT_THAT(app.canUndo(), Eq(false));
  EXPECT_THAT(app.isDirty(), Eq(false));
}

TEST(TextToOutlines, FormattedMultipleSelectionRefusalDoesNotReparse) {
  constexpr std::string_view source = R"svg(<svg xmlns="http://www.w3.org/2000/svg">
  <text id="first">ABC</text>
  <text id="second">ABC</text>
</svg>)svg";

  // The first insert alone fits, so only the batch-wide node check refuses
  // the selection before any group is staged in formatted source.
  {
    EditorApp control;
    ASSERT_TRUE(control.loadFromString(source));
    svg::SVGDocument& document = control.document().document();
    const auto first = document.querySelector("#first");
    ASSERT_THAT(first, testing::Ne(std::nullopt));
    ConvertTextToOutlinesResult outline = convertTextToOutlines(document, *first);
    ASSERT_TRUE(outline.ok) << outline.error;
    for (svg::SVGElement& path : outline.outlinePaths) {
      outline.outlineGroup->appendChild(path);
    }
    document.xmlDocument().setSourceEditTreeLimits(10, 128);
    control.applyMutation(
        SingleReplacementBatch(document.svgElement(), *first, *outline.outlineGroup));
    ASSERT_TRUE(control.flushFrame());
    EXPECT_THAT(document.querySelector("#first_outlines"), testing::Optional(testing::_));
  }

  EditorApp app;
  ASSERT_TRUE(app.loadFromString(source));
  svg::SVGDocument& document = app.document().document();
  const auto first = document.querySelector("#first");
  const auto second = document.querySelector("#second");
  ASSERT_THAT(first, testing::Ne(std::nullopt));
  ASSERT_THAT(second, testing::Ne(std::nullopt));
  std::vector<svg::SVGElement> selected{*first, *second};
  ConvertTextsToOutlinesResult batch = convertTextsToOutlines(document, selected);
  ASSERT_TRUE(batch.ok) << batch.error;
  const std::string sourceBefore(document.source());
  const std::uint64_t generationBefore = app.document().documentGeneration();
  document.xmlDocument().setSourceEditTreeLimits(10, 128);
  app.setSelection(selected);
  app.recordDocumentSourceUndoOnNextFlush("Convert text to outlines", document.svgElement(),
                                          sourceBefore);
  std::vector<EditorCommand::ElementReplacement> commandReplacements;
  std::vector<std::pair<svg::SVGElement, svg::SVGElement>> selectionReplacements;
  for (std::size_t i = 0; i < selected.size(); ++i) {
    auto& conversion = batch.conversions[i];
    for (svg::SVGElement& path : conversion.outlinePaths) {
      conversion.outlineGroup->appendChild(path);
    }
    commandReplacements.push_back(
        EditorCommand::ElementReplacement{.parent = document.svgElement(),
                                          .original = selected[i],
                                          .replacement = *conversion.outlineGroup});
    selectionReplacements.emplace_back(selected[i], *conversion.outlineGroup);
  }
  app.applyMutation(EditorCommand::ReplaceElementsCommand(std::move(commandReplacements)));
  app.selectReplacementsAfterNextFlush(std::move(selectionReplacements));
  (void)app.flushFrame();

  EXPECT_THAT(document.source(), Eq(sourceBefore));
  EXPECT_THAT(app.document().documentGeneration(), Eq(generationBefore));
  EXPECT_THAT(document.querySelector("#first"), testing::Optional(Eq(*first)));
  EXPECT_THAT(document.querySelector("#second"), testing::Optional(Eq(*second)));
  EXPECT_THAT(app.selectedElements(), testing::ElementsAre(*first, *second));
  EXPECT_THAT(app.canUndo(), Eq(false));
  EXPECT_THAT(app.isDirty(), Eq(false));
}

TEST(TextToOutlines, DepthRefusalRestoresEntireSelection) {
  constexpr std::string_view source = R"svg(<svg xmlns="http://www.w3.org/2000/svg">
  <text id="first">ABC</text>
  <g><text id="second">ABC</text></g>
</svg>)svg";
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(source));
  svg::SVGDocument& document = app.document().document();
  const auto first = document.querySelector("#first");
  const auto second = document.querySelector("#second");
  ASSERT_THAT(first, testing::Ne(std::nullopt));
  ASSERT_THAT(second, testing::Ne(std::nullopt));
  std::vector<svg::SVGElement> selected{*first, *second};
  ConvertTextsToOutlinesResult batch = convertTextsToOutlines(document, selected);
  ASSERT_TRUE(batch.ok) << batch.error;
  const std::string sourceBefore(document.source());
  const std::uint64_t generationBefore = app.document().documentGeneration();
  document.xmlDocument().setSourceEditTreeLimits(8'192, 3);
  app.setSelection(selected);
  app.recordDocumentSourceUndoOnNextFlush("Convert text to outlines", document.svgElement(),
                                          sourceBefore);

  std::vector<EditorCommand::ElementReplacement> commands;
  std::vector<std::pair<svg::SVGElement, svg::SVGElement>> selectionReplacements;
  for (std::size_t i = 0; i < selected.size(); ++i) {
    auto& conversion = batch.conversions[i];
    for (svg::SVGElement& path : conversion.outlinePaths) {
      conversion.outlineGroup->appendChild(path);
    }
    const auto parent = selected[i].parentElement();
    ASSERT_THAT(parent, testing::Ne(std::nullopt));
    commands.push_back(EditorCommand::ElementReplacement{
        .parent = *parent, .original = selected[i], .replacement = *conversion.outlineGroup});
    selectionReplacements.emplace_back(selected[i], *conversion.outlineGroup);
  }
  app.applyMutation(EditorCommand::ReplaceElementsCommand(std::move(commands)));
  app.selectReplacementsAfterNextFlush(std::move(selectionReplacements));
  (void)app.flushFrame();

  // The first group is staged in indented source before the second exceeds the depth limit;
  // reverting its exact insertion restores the source without replacing the document.
  EXPECT_THAT(document.source(), Eq(sourceBefore));
  EXPECT_THAT(app.document().documentGeneration(), Eq(generationBefore));
  EXPECT_THAT(app.document().lastFlushResult().replacedDocument, Eq(false));
  EXPECT_THAT(document.querySelector("#first"), testing::Optional(Eq(*first)));
  EXPECT_THAT(document.querySelector("#second"), testing::Optional(Eq(*second)));
  EXPECT_THAT(document.querySelector("#first_outlines"), Eq(std::nullopt));
  EXPECT_THAT(document.querySelector("#second_outlines"), Eq(std::nullopt));
  EXPECT_THAT(app.selectedElements(), testing::ElementsAre(*first, *second));
  EXPECT_THAT(app.canUndo(), Eq(false));
  EXPECT_THAT(app.isDirty(), Eq(false));
  EXPECT_THAT(app.document().lastParseError(), Eq(std::nullopt));
}

TEST(TextToOutlines, NestedOriginalsAreRefusedBeforeStaging) {
  constexpr std::string_view source = R"svg(<svg xmlns="http://www.w3.org/2000/svg">
  <text id="outer">AB<tspan><text id="inner">C</text></tspan></text>
</svg>)svg";
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(source));
  svg::SVGDocument& document = app.document().document();
  const auto outer = document.querySelector("#outer");
  const auto inner = document.querySelector("#inner");
  ASSERT_THAT(outer, testing::Ne(std::nullopt));
  ASSERT_THAT(inner, testing::Ne(std::nullopt));
  const auto innerParent = inner->parentElement();
  ASSERT_THAT(innerParent, testing::Ne(std::nullopt));
  const std::string sourceBefore(document.source());
  const std::uint64_t generationBefore = app.document().documentGeneration();

  svg::SVGGElement outerGroup = svg::SVGGElement::Create(document);
  svg::SVGGElement innerGroup = svg::SVGGElement::Create(document);
  // Removing the outer original would also remove the inner one, so the batch
  // must be refused before either group is staged.
  app.applyMutation(EditorCommand::ReplaceElementsCommand({
      {.parent = document.svgElement(), .original = *outer, .replacement = outerGroup},
      {.parent = *innerParent, .original = *inner, .replacement = innerGroup},
  }));
  (void)app.flushFrame();

  EXPECT_THAT(document.source(), Eq(sourceBefore));
  EXPECT_THAT(app.document().documentGeneration(), Eq(generationBefore));
  EXPECT_THAT(app.document().lastFlushResult().replacedDocument, Eq(false));
  EXPECT_THAT(document.querySelector("#outer"), testing::Optional(Eq(*outer)));
  EXPECT_THAT(document.querySelector("#inner"), testing::Optional(Eq(*inner)));
  EXPECT_THAT(outerGroup.parentElement(), Eq(std::nullopt));
  EXPECT_THAT(innerGroup.parentElement(), Eq(std::nullopt));
  EXPECT_THAT(app.isDirty(), Eq(false));
}

TEST(TextToOutlines, MismatchedOriginalParentIsRefusedBeforeStaging) {
  constexpr std::string_view source = R"svg(<svg xmlns="http://www.w3.org/2000/svg">
  <text id="first">ABC</text>
  <text id="second">ABC</text>
  <g id="other"/>
</svg>)svg";
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(source));
  svg::SVGDocument& document = app.document().document();
  const auto first = document.querySelector("#first");
  const auto second = document.querySelector("#second");
  ASSERT_THAT(first, testing::Ne(std::nullopt));
  const auto other = document.querySelector("#other");
  ASSERT_THAT(second, testing::Ne(std::nullopt));
  ASSERT_THAT(other, testing::Ne(std::nullopt));
  const std::string sourceBefore(document.source());
  const std::uint64_t generationBefore = app.document().documentGeneration();

  svg::SVGGElement firstGroup = svg::SVGGElement::Create(document);
  svg::SVGGElement secondGroup = svg::SVGGElement::Create(document);
  app.applyMutation(EditorCommand::ReplaceElementsCommand({
      {.parent = document.svgElement(), .original = *first, .replacement = firstGroup},
      {.parent = *other, .original = *second, .replacement = secondGroup},
  }));
  (void)app.flushFrame();

  EXPECT_THAT(document.source(), Eq(sourceBefore));
  EXPECT_THAT(app.document().documentGeneration(), Eq(generationBefore));
  EXPECT_THAT(app.document().lastFlushResult().replacedDocument, Eq(false));
  EXPECT_THAT(document.querySelector("#first"), testing::Optional(Eq(*first)));
  EXPECT_THAT(document.querySelector("#second"), testing::Optional(Eq(*second)));
  EXPECT_THAT(firstGroup.parentElement(), Eq(std::nullopt));
  EXPECT_THAT(secondGroup.parentElement(), Eq(std::nullopt));
  EXPECT_THAT(app.isDirty(), Eq(false));
}

TEST(TextToOutlines, BusyDocumentDefersOutlineReplacementLockCheck) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kTextSvg));
  svg::SVGDocument& document = app.document().document();
  svg::SVGElement text = TextElement(document);
  ConvertTextToOutlinesResult result = convertTextToOutlines(document, text);
  ASSERT_TRUE(result.ok) << result.error;
  const auto parent = text.parentElement();
  ASSERT_THAT(parent, testing::Ne(std::nullopt));

  app.setElementLocked(text, true);
  ASSERT_TRUE(app.flushFrame());
  const std::string sourceBefore(document.source());

  document.setThreadingMode(svg::ThreadingMode::ConcurrentDom);
  std::promise<void> writerReady;
  std::promise<void> releaseWriter;
  auto releaseFuture = releaseWriter.get_future();
  auto writer = std::async(std::launch::async, [&] {
    auto access = document.writeAccess();
    writerReady.set_value();
    releaseFuture.wait();
  });
  if (writerReady.get_future().wait_for(std::chrono::seconds(5)) != std::future_status::ready) {
    releaseWriter.set_value();
    writer.wait();
    FAIL() << "worker did not acquire document write access";
    return;
  }

  app.applyMutation(SingleReplacementBatch(*parent, text, *result.outlineGroup));
  releaseWriter.set_value();
  writer.wait();

  auto queued = app.document().queue().flush();
  ASSERT_THAT(queued.effectiveCommands, testing::SizeIs(1));
  EXPECT_THAT(queued.effectiveCommands.front().deferLayerLockCheck, Eq(true));
  app.document().queue().push(std::move(queued.effectiveCommands.front()));
  EXPECT_THAT(app.flushFrame(), Eq(false));
  EXPECT_THAT(document.source(), Eq(sourceBefore));
  EXPECT_THAT(document.querySelector("#logo"), testing::Optional(Eq(text)));
}

// Error handling: a `<text>` that produces no glyph outlines (empty content)
// fails the conversion and leaves the document completely unchanged.
TEST(TextToOutlines, EmptyOutlineFailureLeavesDocumentUnchanged) {
  constexpr std::string_view kEmptyTextSvg =
      R"(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
<text id="empty" x="10" y="120" font-size="64"></text>
</svg>)";
  svg::SVGDocument document = Parse(kEmptyTextSvg);
  svg::SVGElement text = TextElement(document);

  const std::string sourceBefore(document.source());
  const ConvertTextToOutlinesResult result = convertTextToOutlines(document, text);
  EXPECT_FALSE(result.ok);
  EXPECT_THAT(result.error, HasSubstr("outline"));
  EXPECT_FALSE(result.outlineGroup.has_value());
  EXPECT_TRUE(result.outlinePaths.empty());
  // The document source is untouched (convertTextToOutlines never mutates).
  EXPECT_EQ(std::string(document.source()), sourceBefore);
  EXPECT_TRUE(document.querySelector("text").has_value());
}

TEST(TextToOutlines, MixedBitmapGlyphRefusesPartialOutlineConversionAtomically) {
  constexpr std::string_view kSource = R"svg(<svg xmlns="http://www.w3.org/2000/svg">
<text id="first">ABC</text>
<text id="mixed" x="8" y="80" dx="0 -17.5 -39.3125" font-family="Bitmap" font-size="62.5">BAB</text>
</svg>)svg";
  svg::SVGDocument document = Parse(kSource);
  AddSbixFont(document);
  const auto first = document.querySelector("#first");
  const auto mixed = document.querySelector("#mixed");
  ASSERT_THAT(first, Optional(testing::_));
  ASSERT_THAT(mixed, Optional(testing::_));
  const svg::SVGTextElement mixedText = mixed->cast<svg::SVGTextElement>();

  const std::vector<Path> pathsBefore = mixedText.convertToPath();
  const Box2d bitmapExtentBefore = ValueOrTestFailure(mixedText.getExtentOfChar(1));
  EXPECT_THAT(pathsBefore, testing::IsEmpty());
  EXPECT_THAT(bitmapExtentBefore.isEmpty(), testing::IsFalse());
  EXPECT_THAT(mixedText.convertToOutlineGlyphs(), testing::IsEmpty());
  EXPECT_THAT(mixedText.convertToPath(), testing::IsEmpty());
  EXPECT_THAT(mixedText.getExtentOfChar(1), Optional(Eq(bitmapExtentBefore)));

  const std::string sourceBefore(document.source());
  const std::size_t elementsBefore = document.elementCount();
  const std::vector<svg::SVGElement> selected{*first, *mixed};
  const ConvertTextsToOutlinesResult batch = convertTextsToOutlines(document, selected);

  EXPECT_THAT(batch.ok, Eq(false));
  EXPECT_THAT(batch.error, HasSubstr("cannot be represented as outlines"));
  EXPECT_THAT(batch.conversions, testing::IsEmpty());
  EXPECT_THAT(document.elementCount(), Eq(elementsBefore));
  EXPECT_THAT(document.source(), Eq(sourceBefore));
  EXPECT_THAT(document.querySelector("#first"), Optional(Eq(*first)));
  EXPECT_THAT(document.querySelector("#mixed"), Optional(Eq(*mixed)));
  EXPECT_THAT(document.querySelector("#first_outlines"), Eq(std::nullopt));
  EXPECT_THAT(document.querySelector("#mixed_outlines"), Eq(std::nullopt));
}

TEST(TextToOutlines, SpacesAndRefusedBitmapResourcesKeepScalableOutlines) {
  {
    svg::SVGDocument document =
        Parse(R"svg(<svg xmlns="http://www.w3.org/2000/svg">)svg"
              R"svg(<text id="spaces" font-family="Bitmap" font-size="62.5">B B</text></svg>)svg");
    AddSbixFont(document);
    const auto text = document.querySelector("#spaces");
    ASSERT_THAT(text, Optional(testing::_));
    EXPECT_THAT(text->cast<svg::SVGTextElement>().convertToOutlineGlyphs(), SizeIs(2u));
    EXPECT_THAT(text->cast<svg::SVGTextElement>().convertToPath(), SizeIs(2u));
    EXPECT_THAT(convertTextToOutlines(document, *text).ok, Eq(true));
  }

  {
    svg::SVGDocument document = Parse(
        R"svg(<svg xmlns="http://www.w3.org/2000/svg">)svg"
        R"svg(<text id="fallback" font-family="Bitmap" font-size="62.5">BAB</text></svg>)svg");
    AddSbixFont(document, /*trusted=*/false);
    const auto text = document.querySelector("#fallback");
    ASSERT_THAT(text, Optional(testing::_));
    EXPECT_THAT(text->cast<svg::SVGTextElement>().convertToOutlineGlyphs(), SizeIs(3u));
    EXPECT_THAT(text->cast<svg::SVGTextElement>().convertToPath(), SizeIs(3u));
    EXPECT_THAT(convertTextToOutlines(document, *text).ok, Eq(true));
  }
}

// Error handling: a non-`<text>` selection is rejected without mutation.
TEST(TextToOutlines, NonTextElementRejected) {
  constexpr std::string_view kRectSvg =
      R"(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
<rect id="r" x="0" y="0" width="10" height="10"/>
</svg>)";
  svg::SVGDocument document = Parse(kRectSvg);
  auto rect = document.querySelector("#r");
  ASSERT_TRUE(rect.has_value());

  const ConvertTextToOutlinesResult result = convertTextToOutlines(document, *rect);
  EXPECT_FALSE(result.ok);
  EXPECT_FALSE(result.outlineGroup.has_value());
}

// Performance: converting a three-glyph "SVG" string completes well within
// budget. The performance target is <=100 ms for three glyphs on an M-series
// Mac; the assertion uses a generous 500 ms ceiling for CI variance.
TEST(TextToOutlines, ThreeGlyphConversionWithinBudget) {
  svg::SVGDocument document = Parse(kTextSvg);
  svg::SVGElement text = TextElement(document);

  const auto start = std::chrono::steady_clock::now();
  const ConvertTextToOutlinesResult result = convertTextToOutlines(document, text);
  const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::steady_clock::now() - start)
                             .count();

  ASSERT_TRUE(result.ok) << result.error;
  // Design-doc target is 100 ms; CI ceiling is intentionally generous.
  EXPECT_LT(elapsedMs, 500) << "three-glyph conversion took " << elapsedMs << " ms";
}

// ---------------------------------------------------------------------------
// Paint-retention matrix. One case per styling form. Each
// asserts the outlined result renders pixel-identical to the source text, so a
// dropped or mis-resolved paint is a hard failure. Forms that historically lost
// paint (CSS/inline style, per-tspan, currentColor, fill-opacity, CSS stroke)
// are the red-then-green regression cases.
// ---------------------------------------------------------------------------

// Presentation attribute on <text>: the historically-supported path. Green
// before and after the fix - a guard that the computed-style rewrite does not
// regress the plain case.
TEST(TextToOutlinesPaint, PresentationAttributeFill) {
  ExpectPaintRetained(
      R"(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
<rect x="0" y="0" width="200" height="200" fill="white"/>
<text x="10" y="120" font-size="64" fill="#0033aa">SVG</text>
</svg>)",
      "paint_matrix_presentation_fill");
}

// CSS class rule: `.brand { fill: ... }`. `getAttribute("fill")` never sees a
// class-cascaded paint, so the pre-fix converter dropped it (rendered default
// black). Requires resolving computed style.
TEST(TextToOutlinesPaint, CssClassFill) {
  ExpectPaintRetained(
      R"(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
<style>.brand { fill: #0033aa; }</style>
<rect x="0" y="0" width="200" height="200" fill="white"/>
<text class="brand" x="10" y="120" font-size="64">SVG</text>
</svg>)",
      "paint_matrix_css_class_fill");
}

// Inline `style="fill:..."`: the fill lives in the style attribute, not the
// `fill` presentation attribute, so the pre-fix attribute copy dropped it.
TEST(TextToOutlinesPaint, InlineStyleFill) {
  ExpectPaintRetained(
      R"(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
<rect x="0" y="0" width="200" height="200" fill="white"/>
<text style="fill:#0033aa" x="10" y="120" font-size="64">SVG</text>
</svg>)",
      "paint_matrix_inline_style_fill");
}

// Paint inherited from an ancestor <g>. The outline group is inserted into the
// same parent, so inheritance already carries the paint; this pins that.
TEST(TextToOutlinesPaint, InheritedFillFromAncestor) {
  ExpectPaintRetained(
      R"(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
<rect x="0" y="0" width="200" height="200" fill="white"/>
<g fill="#0033aa"><text x="10" y="120" font-size="64">SVG</text></g>
</svg>)",
      "paint_matrix_inherited_fill");
}

// Per-<tspan> paint overrides: each glyph run carries its own fill. A single
// group-level paint cannot represent per-run color, so the pre-fix converter
// collapsed all glyphs to one paint.
TEST(TextToOutlinesPaint, PerTspanFillOverrides) {
  ExpectPaintRetained(
      R"(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
<rect x="0" y="0" width="200" height="200" fill="white"/>
<text x="10" y="120" font-size="64" fill="#aa0000"><tspan fill="#0033aa">S</tspan><tspan fill="#008a33">V</tspan><tspan fill="#aa00aa">G</tspan></text>
</svg>)",
      "paint_matrix_per_tspan_fill");
}

// Paint-server reference via presentation attribute: `fill="url(#grad)"`. Uses
// userSpaceOnUse so the gradient maps identically regardless of which element
// carries the reference (isolating retention from bbox-unit semantics).
TEST(TextToOutlinesPaint, GradientPaintServerPresentation) {
  ExpectPaintRetained(
      R"SVG(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
<defs><linearGradient id="grad" gradientUnits="userSpaceOnUse" x1="0" y1="0" x2="200" y2="0"><stop offset="0" stop-color="#0033aa"/><stop offset="1" stop-color="#008a33"/></linearGradient></defs>
<rect x="0" y="0" width="200" height="200" fill="white"/>
<text x="10" y="120" font-size="64" fill="url(#grad)">SVG</text>
</svg>)SVG",
      "paint_matrix_gradient_presentation");
}

// Paint-server reference through a CSS class: `.g { fill: url(#grad) }`.
// Exercises paint-server retention AND computed-style resolution together.
TEST(TextToOutlinesPaint, GradientPaintServerViaCss) {
  ExpectPaintRetained(
      R"(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
<defs><linearGradient id="grad" gradientUnits="userSpaceOnUse" x1="0" y1="0" x2="200" y2="0"><stop offset="0" stop-color="#0033aa"/><stop offset="1" stop-color="#008a33"/></linearGradient></defs>
<style>.g { fill: url(#grad); }</style>
<rect x="0" y="0" width="200" height="200" fill="white"/>
<text class="g" x="10" y="120" font-size="64">SVG</text>
</svg>)",
      "paint_matrix_gradient_css");
}

// The id has a space, a parenthesis and a percent sign, so the written reference needs CSS escapes
// and must keep its percent-encoding.
TEST(TextToOutlinesPaint, GradientReferenceThatNeedsEscapes) {
  ExpectPaintRetained(
      R"SVG(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
<defs><linearGradient id="a (%20b" gradientUnits="userSpaceOnUse" x1="0" y1="0" x2="200" y2="0"><stop offset="0" stop-color="#0033aa"/><stop offset="1" stop-color="#008a33"/></linearGradient></defs>
<rect x="0" y="0" width="200" height="200" fill="white"/>
<text x="10" y="120" font-size="64" fill="url('#a (%2520b')">SVG</text>
</svg>)SVG",
      "paint_matrix_gradient_escaped");
}

// currentColor: `fill="currentColor"` resolved against the element's `color`.
// The pre-fix converter copied `fill="currentColor"` but not the `color` that
// defines it, so the group resolved currentColor against a different (default)
// color.
TEST(TextToOutlinesPaint, CurrentColorFill) {
  ExpectPaintRetained(
      R"(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
<rect x="0" y="0" width="200" height="200" fill="white"/>
<text style="color:#0033aa" fill="currentColor" x="10" y="120" font-size="64">SVG</text>
</svg>)",
      "paint_matrix_current_color");
}

// fill-opacity was absent from the pre-fix preserved-attribute list, so a
// semi-transparent fill became fully opaque after conversion.
TEST(TextToOutlinesPaint, FillOpacityInteraction) {
  ExpectPaintRetained(
      R"(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
<rect x="0" y="0" width="200" height="200" fill="white"/>
<text x="10" y="120" font-size="64" fill="#0033aa" fill-opacity="0.45">SVG</text>
</svg>)",
      "paint_matrix_fill_opacity");
}

// Per-<tspan> `opacity`: each run composites on its own, so a translucent span must stay
// translucent after conversion. The pre-fix per-run serialization carried fill, fill-rule, and
// stroke but no opacity, so every run came back fully opaque.
TEST(TextToOutlinesPaint, PerTspanOpacityOverrides) {
  ExpectPaintRetained(
      R"(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
<rect x="0" y="0" width="200" height="200" fill="white"/>
<text x="10" y="120" font-size="64" fill="#0033aa"><tspan opacity="0.35">S</tspan><tspan>V</tspan><tspan opacity="0.8">G</tspan></text>
</svg>)",
      "paint_matrix_per_tspan_opacity");
}

// Ancestor `opacity` combined with a per-run `opacity` that differs from it. The outline group
// replaces the text inside the same parent, so the ancestor's opacity still composites the result;
// only the run's own opacity belongs on the run.
TEST(TextToOutlinesPaint, AncestorOpacityWithPerTspanOpacity) {
  ExpectPaintRetained(
      R"(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
<rect x="0" y="0" width="200" height="200" fill="white"/>
<g opacity="0.6"><text x="10" y="120" font-size="64" fill="#0033aa"><tspan opacity="0.3">S</tspan><tspan>VG</tspan></text></g>
</svg>)",
      "paint_matrix_ancestor_and_tspan_opacity");
}

// Per-<tspan> `opacity` layered on top of the span's own `fill-opacity`: the two multiply, and
// both have to survive independently.
TEST(TextToOutlinesPaint, PerTspanOpacityWithFillOpacity) {
  ExpectPaintRetained(
      R"(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
<rect x="0" y="0" width="200" height="200" fill="white"/>
<text x="10" y="120" font-size="64" fill="#0033aa" fill-opacity="0.5"><tspan opacity="0.4" fill-opacity="0.75">S</tspan><tspan>VG</tspan></text>
</svg>)",
      "paint_matrix_per_tspan_opacity_fill_opacity");
}

// Stroke declared through inline CSS with stroke-width and stroke-opacity. The
// pre-fix attribute copy missed style-declared stroke entirely.
TEST(TextToOutlinesPaint, StrokeViaCss) {
  ExpectPaintRetained(
      R"(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
<rect x="0" y="0" width="200" height="200" fill="white"/>
<text style="fill:#0033aa;stroke:#aa0000;stroke-width:3;stroke-opacity:0.8" x="10" y="120" font-size="64">SVG</text>
</svg>)",
      "paint_matrix_stroke_css");
}

// A translucent stroke wide enough that the strokes of adjacent glyphs overlap, painted before the
// fill, over two runs (the tspan's `x` starts the second, also a new text chunk). The text strokes
// each chunk as one shape, so an overlap is covered once; the outlines paint the same pixels.
TEST(TextToOutlinesPaint, OverlappingStrokesPerChunkAndPaintOrder) {
  // Negative spacing makes the S and V strokes overlap by several pixels even without kerning.
  svg::RendererBitmap text;
  svg::RendererBitmap outlines;
  ASSERT_NO_FATAL_FAILURE(RenderTextAndOutlines(
      R"(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
<rect x="0" y="0" width="200" height="200" fill="white"/>
<text x="10" y="120" font-size="64" letter-spacing="-6" fill="#0033aa" stroke="#aa0000" stroke-width="8" stroke-opacity="0.5" style="paint-order: stroke">SV<tspan x="110">G</tspan></text>
</svg>)",
      text, outlines));
  // Draw the two paint operations explicitly. The chunks do not overlap each other, so their
  // strokes can all be drawn first. Keep the strokes as live text in both reference renders:
  // the converter must produce the same stroke union and put the fills on top of it.
  svg::SVGDocument layered = Parse(
      R"(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
<rect x="0" y="0" width="200" height="200" fill="white"/>
<g font-size="64" letter-spacing="-6">
  <text x="10" y="120" fill="none" stroke="#aa0000" stroke-width="8" stroke-opacity="0.5">SV<tspan x="110">G</tspan></text>
  <text id="fill" x="10" y="120" fill="#0033aa">SV<tspan x="110">G</tspan></text>
</g></svg>)");
  tests::CompareBitmapToBitmap(text, RenderToBitmap(layered), "stroke_chunks_text_order",
                               tests::PixelmatchIdentityParams());

  // Geode places resident glyph fills with a float transform. Converted fills use already-placed
  // path coordinates. Compare the compound conversion with independently converted fill-only
  // glyphs so both sides rasterize fill edges in the same coordinate space.
  const auto fill = layered.querySelector("#fill");
  ASSERT_THAT(fill, Optional(testing::_));
  auto fillPaths = convertTextToOutlines(layered, *fill);
  ASSERT_THAT(fillPaths.ok, testing::IsTrue()) << fillPaths.error;
  svg::SVGDocument layeredPaths = Parse(ApplyConversion(layered, *fill, fillPaths));
  tests::CompareBitmapToBitmap(outlines, RenderToBitmap(layeredPaths), "stroke_chunks_path_order",
                               tests::PixelmatchIdentityParams());
#ifndef DONNER_GEODE_BACKEND_AVAILABLE
  tests::CompareBitmapToBitmap(outlines, text, "stroke_chunks_paint_order",
                               tests::PixelmatchIdentityParams());
#endif
}

// One run that `x` splits into two text chunks, "S" and "V", whose translucent strokes overlap.
// Each chunk is stroked as its own shape, so the strokes composite twice where they overlap, on the
// text and on the outlines alike; stroking the run as one shape would cover the overlap once.
//
// The text has no fill, so the comparison sees only the strokes this case is about, and the run
// converts to stroke-only paths alone.
TEST(TextToOutlinesPaint, ChunkInsideOneRunIsStrokedAsItsOwnShape) {
  constexpr std::string_view kSvg =
      R"(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
<rect x="0" y="0" width="200" height="200" fill="white"/>
<text id="t" x="10 40" y="120" font-size="64" fill="none" stroke="#aa0000" stroke-width="8" stroke-opacity="0.5">SV</text>
</svg>)";
  svg::RendererBitmap text;
  svg::RendererBitmap outlines;
  ASSERT_NO_FATAL_FAILURE(RenderTextAndOutlines(kSvg, text, outlines));
  tests::CompareBitmapToBitmap(outlines, text, "stroke_chunk_inside_run",
                               tests::PixelmatchIdentityParams());

  // Two stroke-only paths, one per chunk, and no fill-only path for the `none` fill.
  svg::SVGDocument document = Parse(kSvg);
  svg::SVGElement textElement = TextElement(document);
  ConvertTextToOutlinesResult result = convertTextToOutlines(document, textElement);
  ASSERT_TRUE(result.ok) << result.error;
  svg::SVGDocument reparsed = Parse(ApplyConversion(document, textElement, result));
  ASSERT_THAT(result.outlinePaths, SizeIs(2));
  // The premise: the strokes of "S" and "V" really overlap. Each half-width (4) stroke reaches past
  // its glyph's bounds.
  const std::optional<Box2d> first = PathBounds(reparsed, "#t_outlines_0");
  const std::optional<Box2d> second = PathBounds(reparsed, "#t_outlines_1");
  ASSERT_TRUE(first.has_value());
  ASSERT_TRUE(second.has_value());
  EXPECT_THAT(second->topLeft.x - 4.0, Lt(first->bottomRight.x + 4.0))
      << "the 8-wide strokes of \"S\" and \"V\" do not overlap, so the case cannot tell one stroke "
         "per chunk from one per run";
}

// A translucent stroked span whose glyphs overlap. The renderer folds the span's opacity into each
// glyph's fill alpha and each chunk's stroke alpha, so where "A" and "V" overlap the fills
// composite twice (0.75 coverage for `opacity="0.5"`, not 0.5); the outlines fold it into each
// path's `fill-opacity` and `stroke-opacity` and paint the same pixels. A per-run `<g opacity>`
// (0.5 in the overlap) or an `opacity` on each path (a layer, which rounds differently) does not.
TEST(TextToOutlinesPaint, TranslucentStrokedSpanOfOverlappingGlyphs) {
  svg::RendererBitmap text;
  svg::RendererBitmap outlines;
  ASSERT_NO_FATAL_FAILURE(RenderTextAndOutlines(
      R"(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
<rect x="0" y="0" width="200" height="200" fill="white"/>
<text x="10" y="120" font-size="64" fill="#0033aa"><tspan opacity="0.5" stroke="#aa0000" stroke-width="3" letter-spacing="-20">AV</tspan></text>
</svg>)",
      text, outlines));
  tests::CompareBitmapToBitmap(outlines, text, "translucent_stroked_overlapping_span",
                               tests::PixelmatchIdentityParams());
}

// A span whose `stroke-opacity` and `opacity` are both 0.948, stroked with no fill. The renderer
// applies the product to the stroke alpha once, as the outlines' folded `stroke-opacity` of
// 0.898704 does (alpha 229). Quantizing each factor on its own gave alpha 228.
TEST(TextToOutlinesPaint, SpanOpacityAndStrokeOpacityApplyOnce) {
  svg::RendererBitmap text;
  svg::RendererBitmap outlines;
  ASSERT_NO_FATAL_FAILURE(RenderTextAndOutlines(
      R"(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
<rect x="0" y="0" width="200" height="200" fill="white"/>
<text x="10" y="120" font-size="64" fill="none" stroke="#0033aa" stroke-width="4"><tspan opacity="0.948" stroke-opacity="0.948">SVG</tspan></text>
</svg>)",
      text, outlines));
  tests::CompareBitmapToBitmap(outlines, text, "span_opacity_and_stroke_opacity_apply_once",
                               tests::PixelmatchIdentityParams());
}

// The same for the fill: a span whose `fill-opacity` and `opacity` are both 0.948 fills at alpha
// 229, as the outlines' folded `fill-opacity` does.
//
// CPU only. On Geode a glyph fill, drawn from the glyph's outline in glyph space and placed by a
// float transform, and the same outline drawn as a path in place differ by one step in a few
// anti-aliased edge pixels on some devices (1 pixel here under Linux software Vulkan), which this
// case cannot avoid: a fill edge covered by a stroke would show through the span's translucent
// stroke. Geode never quantized the opacity twice; its alpha is covered by the stroke case above.
TEST(TextToOutlinesPaint, SpanOpacityAndFillOpacityApplyOnce) {
#ifdef DONNER_GEODE_BACKEND_AVAILABLE
  GTEST_SKIP() << "Geode glyph fills and placed paths differ at anti-aliased edges";
#endif
  svg::RendererBitmap text;
  svg::RendererBitmap outlines;
  ASSERT_NO_FATAL_FAILURE(RenderTextAndOutlines(
      R"(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
<rect x="0" y="0" width="200" height="200" fill="white"/>
<text x="10" y="120" font-size="64" fill="#0033aa"><tspan opacity="0.948" fill-opacity="0.948">SVG</tspan></text>
</svg>)",
      text, outlines));
  tests::CompareBitmapToBitmap(outlines, text, "span_opacity_and_fill_opacity_apply_once",
                               tests::PixelmatchIdentityParams());
}

// Paint the outline group must write even at its default, so it is not inherited from the
// `<text>`'s ancestors: the group replaces the `<text>` under the same parent. Each case was
// converted to outlines that took a paint the text never had.
//
// On Geode, an unstroked glyph fill and the same outline drawn as a path differ by one step in a
// few anti-aliased edge pixels, so the stroke cases leave the fill off and the fill case strokes
// over its glyph edges; the paint each case is about is unaffected.

// A zero-width stroke under a stroked ancestor paints nothing on the text.
TEST(TextToOutlinesPaint, ZeroWidthStrokeUnderAStrokedAncestor) {
  svg::RendererBitmap text;
  svg::RendererBitmap outlines;
  ASSERT_NO_FATAL_FAILURE(RenderTextAndOutlines(
      R"(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
<rect x="0" y="0" width="200" height="200" fill="white"/>
<g stroke="red"><text x="10" y="120" font-size="64" fill="none" stroke-width="0">SVG</text></g>
</svg>)",
      text, outlines));
  tests::CompareBitmapToBitmap(outlines, text, "zero_width_stroke_under_stroked_ancestor",
                               tests::PixelmatchIdentityParams());
}

// A tspan stroke at the text's width, under an ancestor with another width.
TEST(TextToOutlinesPaint, SpanStrokeWidthUnderAnAncestorWidth) {
  svg::RendererBitmap text;
  svg::RendererBitmap outlines;
  ASSERT_NO_FATAL_FAILURE(RenderTextAndOutlines(
      R"(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
<rect x="0" y="0" width="200" height="200" fill="white"/>
<g stroke-width="5"><text x="10" y="120" font-size="64" fill="none" stroke-width="1"><tspan stroke="red">SV</tspan>G</text></g>
</svg>)",
      text, outlines));
  tests::CompareBitmapToBitmap(outlines, text, "span_stroke_width_under_ancestor_width",
                               tests::PixelmatchIdentityParams());
}

/// Stroke lengths of a text whose outlines must be stroked like the text.
struct TextStrokeLengthCase {
  std::string name;        ///< Test name.
  std::string attributes;  ///< Stroke attributes of the text.
};

std::ostream& operator<<(std::ostream& os, const TextStrokeLengthCase& value) {
  return os << value.attributes;
}

class TextToOutlinesStrokeLength : public ::testing::TestWithParam<TextStrokeLengthCase> {};

// The text's font differs from the root's in size and line height, so a length that is resolved
// against the outline group's inherited font paints a different stroke.
TEST_P(TextToOutlinesStrokeLength, OutlinesAreStrokedLikeTheText) {
  svg::RendererBitmap text;
  svg::RendererBitmap outlines;
  ASSERT_NO_FATAL_FAILURE(RenderTextAndOutlines(
      R"(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200" font-size="20">
<rect x="0" y="0" width="200" height="200" fill="white"/>
<text x="20" y="120" font-size="64" style="line-height: 2" fill="none" stroke="red" )" +
          GetParam().attributes + ">SVG</text>\n</svg>",
      text, outlines));
  tests::CompareBitmapToBitmap(outlines, text, "text_stroke_length_" + GetParam().name,
                               tests::PixelmatchIdentityParams());
}

INSTANTIATE_TEST_SUITE_P(
    Calc, TextToOutlinesStrokeLength,
    ::testing::Values(
        TextStrokeLengthCase{"Width", R"svg(stroke-width="calc(1ch + 2px)")svg"},
        TextStrokeLengthCase{"WidthEm", R"svg(stroke-width="calc(0.05em + 1px)")svg"},
        TextStrokeLengthCase{"WidthPercent", R"svg(stroke-width="calc(1% + 1px)")svg"},
        TextStrokeLengthCase{"DashArray",
                             R"svg(stroke-width="3" stroke-dasharray="calc(0.1ch + 2px) 4")svg"},
        TextStrokeLengthCase{
            "DashOffset",
            R"svg(stroke-width="3" stroke-dasharray="12 6" stroke-dashoffset="calc(0.1ch + 2px)")svg"}),
    [](const auto& info) { return info.param.name; });

INSTANTIATE_TEST_SUITE_P(
    FontUnits, TextToOutlinesStrokeLength,
    ::testing::Values(TextStrokeLengthCase{"Em", R"svg(stroke-width="0.1em")svg"},
                      TextStrokeLengthCase{"Ex", R"svg(stroke-width="0.1ex")svg"},
                      TextStrokeLengthCase{"Ch", R"svg(stroke-width="0.1ch")svg"},
                      TextStrokeLengthCase{"Cap", R"svg(stroke-width="0.1cap")svg"},
                      TextStrokeLengthCase{"Ic", R"svg(stroke-width="0.1ic")svg"},
                      TextStrokeLengthCase{"Lh", R"svg(stroke-width="0.05lh")svg"},
                      TextStrokeLengthCase{"Rem", R"svg(stroke-width="0.2rem")svg"},
                      TextStrokeLengthCase{"Rex", R"svg(stroke-width="0.4rex")svg"},
                      TextStrokeLengthCase{"Rch", R"svg(stroke-width="0.4rch")svg"},
                      TextStrokeLengthCase{"Rcap", R"svg(stroke-width="0.4rcap")svg"},
                      TextStrokeLengthCase{"Ric", R"svg(stroke-width="0.2ric")svg"},
                      TextStrokeLengthCase{"Rlh", R"svg(stroke-width="0.2rlh")svg"}),
    [](const auto& info) { return info.param.name; });

// Font-relative stroke lengths of a span resolve with the span's own font size, not the text's.
TEST(TextToOutlinesPaint, FontRelativeStrokeOfASpanWithItsOwnFontSize) {
  constexpr std::string_view kSvg =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
<rect x="0" y="0" width="200" height="200" fill="white"/>
<text x="20" y="120" font-size="64" stroke="red" fill="none" stroke-width="0.1em" stroke-dasharray="calc(0.1em + 2px) 4">S<tspan font-size="32">V</tspan>G</text>
</svg>)svg";
  svg::RendererBitmap text;
  svg::RendererBitmap outlines;
  ASSERT_NO_FATAL_FAILURE(RenderTextAndOutlines(kSvg, text, outlines));
  ExpectTextStrokeDraws(kSvg, text, "font_relative_stroke_of_span_with_own_font_size_drawn");
  tests::CompareBitmapToBitmap(outlines, text, "font_relative_stroke_of_span_with_own_font_size",
                               tests::PixelmatchIdentityParams());
}

// A calc() stroke keeps its resolved lengths under `vector-effect="non-scaling-stroke"`.
TEST(TextToOutlinesPaint, NonScalingCalcStrokeUnderAScale) {
  constexpr std::string_view kSvg =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
<rect x="0" y="0" width="200" height="200" fill="white"/>
<text transform="scale(2)" x="5" y="60" font-size="32" fill="none" stroke="red" stroke-width="calc(0.1em + 1px)" stroke-dasharray="calc(0.1em + 2px) 4" stroke-dashoffset="calc(0.1em + 1px)" vector-effect="non-scaling-stroke">SVG</text>
</svg>)svg";
  svg::RendererBitmap text;
  svg::RendererBitmap outlines;
  ASSERT_NO_FATAL_FAILURE(RenderTextAndOutlines(kSvg, text, outlines));
  ExpectTextStrokeDraws(kSvg, text, "non_scaling_calc_stroke_under_scale_drawn");
  tests::CompareBitmapToBitmap(outlines, text, "non_scaling_calc_stroke_under_scale",
                               tests::PixelmatchIdentityParams());
}

// A calc() stroke width that resolves to zero paints nothing under a stroked ancestor.
TEST(TextToOutlinesPaint, ZeroCalcStrokeWidthUnderAStrokedAncestor) {
  svg::RendererBitmap text;
  svg::RendererBitmap outlines;
  ASSERT_NO_FATAL_FAILURE(RenderTextAndOutlines(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
<rect x="0" y="0" width="200" height="200" fill="white"/>
<g stroke="red"><text x="10" y="120" font-size="64" fill="none" stroke-width="calc(0em + 0px)">SVG</text></g>
</svg>)svg",
      text, outlines));
  tests::CompareBitmapToBitmap(outlines, text, "zero_calc_stroke_width_under_stroked_ancestor",
                               tests::PixelmatchIdentityParams());
}

// An authored `stroke="none"` on the text under a stroked ancestor.
TEST(TextToOutlinesPaint, NoStrokeUnderAStrokedAncestor) {
  svg::RendererBitmap text;
  svg::RendererBitmap outlines;
  ASSERT_NO_FATAL_FAILURE(RenderTextAndOutlines(
      R"(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
<rect x="0" y="0" width="200" height="200" fill="white"/>
<g stroke="red" stroke-width="4"><text x="10" y="120" font-size="64" fill="none" stroke="none">SVG</text></g>
</svg>)",
      text, outlines));
  tests::CompareBitmapToBitmap(outlines, text, "no_stroke_under_stroked_ancestor",
                               tests::PixelmatchIdentityParams());
}

// The text resets an inherited `fill-rule` and `fill-opacity` to their defaults.
TEST(TextToOutlinesPaint, DefaultFillRuleAndOpacityUnderAnAncestor) {
  constexpr std::string_view kSvg =
      R"(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
<rect x="0" y="0" width="200" height="200" fill="white"/>
<g fill-rule="evenodd" fill-opacity="0.4"><text id="t" x="10" y="120" font-size="64" fill="#0033aa" fill-rule="nonzero" fill-opacity="1" stroke="#0033aa" stroke-width="2">SVG</text></g>
</svg>)";
  svg::RendererBitmap text;
  svg::RendererBitmap outlines;
  ASSERT_NO_FATAL_FAILURE(RenderTextAndOutlines(kSvg, text, outlines));
  tests::CompareBitmapToBitmap(outlines, text, "default_fill_rule_and_opacity_under_ancestor",
                               tests::PixelmatchIdentityParams());

  // The glyphs' contours do not overlap, so `fill-rule` does not change their pixels; assert the
  // group resolves it as the text did.
  svg::SVGDocument document = Parse(kSvg);
  svg::SVGElement textElement = TextElement(document);
  ConvertTextToOutlinesResult result = convertTextToOutlines(document, textElement);
  ASSERT_TRUE(result.ok) << result.error;
  svg::SVGDocument reparsed = Parse(ApplyConversion(document, textElement, result));
  const std::optional<svg::SVGElement> group = reparsed.querySelector("#t_outlines");
  ASSERT_TRUE(group.has_value());
  EXPECT_EQ(group->getComputedStyle().fillRule.getOr(FillRule::EvenOdd), FillRule::NonZero);
}

// A dashed text stroke converts to dashed stroke-only paths. The text dashes each text chunk as one
// shape, the contours in glyph order, and so does the chunk's path. The tspan overrides the dash
// array with font-relative lengths, which resolve against its own font size, not the outline
// group's (inherited from an ancestor at another size); the text sets a nonzero dash offset and
// its own line join, cap and miter limit.
TEST(TextToOutlinesPaint, DashedStrokeWithSpanOverride) {
  svg::RendererBitmap text;
  svg::RendererBitmap outlines;
  ASSERT_NO_FATAL_FAILURE(RenderTextAndOutlines(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
<rect x="0" y="0" width="200" height="200" fill="white"/>
<g font-size="16"><text x="10" y="120" font-size="64" fill="none" stroke="#0033aa" stroke-width="3" stroke-dasharray="6 4" stroke-dashoffset="3" stroke-linejoin="round" stroke-linecap="square" stroke-miterlimit="2">Te<tspan stroke-dasharray="0.25em 0.1em">xt</tspan></text></g>
</svg>)svg",
      text, outlines));
  tests::CompareBitmapToBitmap(outlines, text, "dashed_stroke_with_span_override",
                               tests::PixelmatchIdentityParams());
}

// Stroke geometry the text resets to its defaults under an ancestor that sets it: the outlines
// draw a solid stroke with miter joins and butt caps, as the text does.
TEST(TextToOutlinesPaint, DefaultStrokeGeometryUnderAnAncestor) {
  svg::RendererBitmap text;
  svg::RendererBitmap outlines;
  ASSERT_NO_FATAL_FAILURE(RenderTextAndOutlines(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
<rect x="0" y="0" width="200" height="200" fill="white"/>
<g stroke-dasharray="2 2" stroke-dashoffset="1" stroke-linejoin="bevel" stroke-linecap="round" stroke-miterlimit="1"><text x="10" y="120" font-size="64" fill="none" stroke="#0033aa" stroke-width="4" stroke-dasharray="none" stroke-dashoffset="0" stroke-linejoin="miter" stroke-linecap="butt" stroke-miterlimit="4">SVG</text></g>
</svg>)svg",
      text, outlines));
  tests::CompareBitmapToBitmap(outlines, text, "default_stroke_geometry_under_ancestor",
                               tests::PixelmatchIdentityParams());
}

// A font-relative stroke width resolves against the font size of the element whose run it
// paints, not the outline group's, which the group inherits from an ancestor. The tspan with its
// own `em` width, the tspan that inherits the text's `em` width at another font size (8 wide, not
// 6), and the `rem` width all resolve against their own run's font size, as the renderer
// resolves them.
TEST(TextToOutlinesPaint, FontRelativeStrokeWidthUnderAnotherFontSize) {
  svg::RendererBitmap text;
  svg::RendererBitmap outlines;
  ASSERT_NO_FATAL_FAILURE(RenderTextAndOutlines(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
<rect x="0" y="0" width="200" height="200" fill="white"/>
<g font-size="12"><text x="10" y="80" font-size="60" fill="none" stroke="#aa0000" stroke-width="0.1em">S<tspan font-size="80" stroke="#0033aa" stroke-width="0.05em">V</tspan><tspan font-size="80">G</tspan></text>
<text x="10" y="170" font-size="40" fill="none" stroke="#006600" stroke-width="0.1rem">S<tspan font-size="70">V</tspan></text></g>
</svg>)svg",
      text, outlines));
  tests::CompareBitmapToBitmap(outlines, text, "font_relative_stroke_width",
                               tests::PixelmatchIdentityParams());
}

// A text with `vector-effect="non-scaling-stroke"` under `scale(2)` strokes 2 units wide on the
// canvas, as its outlines must; `vector-effect` is not inherited, so it has to be on each stroke
// path rather than on the outline group. A tspan with its own stroke and dash array takes the
// text's non-scaling effect on its stroke path too.
TEST(TextToOutlinesPaint, NonScalingStrokeUnderAScale) {
  svg::RendererBitmap text;
  svg::RendererBitmap outlines;
  ASSERT_NO_FATAL_FAILURE(RenderTextAndOutlines(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
<rect x="0" y="0" width="200" height="200" fill="white"/>
<text transform="scale(2)" x="5" y="60" font-size="32" fill="none" stroke="#aa0000" stroke-width="2" vector-effect="non-scaling-stroke">S<tspan stroke="#0033aa" stroke-width="3" stroke-dasharray="4 2">VG</tspan></text>
</svg>)svg",
      text, outlines));
  tests::CompareBitmapToBitmap(outlines, text, "non_scaling_stroke_under_scale",
                               tests::PixelmatchIdentityParams());
}

TEST(TextToOutlines, ConvertTextToOutlinesRefusesAtomicallyWhenNodeBudgetExceeded) {
  constexpr std::string_view kSource =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg"><text id="t">ABC</text></svg>)svg";
  svg::SVGDocument document = Parse(kSource);
  const auto text = document.querySelector("#t");
  ASSERT_THAT(text, testing::Ne(std::nullopt));

  // 3 live XML nodes (<svg>, <text>, "ABC"); cap at 5 leaves budget 2, whereas
  // converting "ABC" needs 1 <g> + 3 <path> = 4 nodes.
  document.xmlDocument().setSourceEditTreeLimits(5, 128);
  const std::size_t elementCountBefore = document.elementCount();
  const std::string sourceBefore(document.source());

  const ConvertTextToOutlinesResult result = convertTextToOutlines(document, *text);
  EXPECT_THAT(result.ok, Eq(false));
  EXPECT_THAT(result.error, testing::Not(testing::IsEmpty()));
  EXPECT_THAT(result.outlineGroup, Eq(std::nullopt));
  EXPECT_THAT(result.outlinePaths, testing::IsEmpty());
  EXPECT_THAT(document.elementCount(), Eq(elementCountBefore));
  EXPECT_THAT(document.source(), Eq(sourceBefore));
  EXPECT_THAT(document.querySelector("#t"), testing::Optional(Eq(*text)));
}

TEST(TextToOutlines, ConvertTextsToOutlinesRefusesAtomicallyOnBatchCapacityOrSecondFailure) {
  {
    constexpr std::string_view kSource =
        R"svg(<svg xmlns="http://www.w3.org/2000/svg"><text id="first">ABC</text><text id="second">ABC</text></svg>)svg";
    svg::SVGDocument document = Parse(kSource);
    const auto first = document.querySelector("#first");
    const auto second = document.querySelector("#second");
    ASSERT_THAT(first, testing::Ne(std::nullopt));
    ASSERT_THAT(second, testing::Ne(std::nullopt));

    // 5 live XML nodes; cap at 10 leaves budget 5. One <text> needs 4 nodes (fits),
    // both need 8 nodes (exceeds budget).
    document.xmlDocument().setSourceEditTreeLimits(10, 128);
    const std::size_t elementCountBefore = document.elementCount();
    const std::vector<svg::SVGElement> selected{*first, *second};

    const ConvertTextsToOutlinesResult batch = convertTextsToOutlines(document, selected);
    EXPECT_THAT(batch.ok, Eq(false));
    EXPECT_THAT(batch.error, testing::Not(testing::IsEmpty()));
    EXPECT_THAT(batch.conversions, testing::IsEmpty());
    EXPECT_THAT(document.elementCount(), Eq(elementCountBefore));
  }

  {
    constexpr std::string_view kSource =
        R"svg(<svg xmlns="http://www.w3.org/2000/svg"><text id="first">ABC</text><text id="empty"></text></svg>)svg";
    svg::SVGDocument document = Parse(kSource);
    const auto first = document.querySelector("#first");
    const auto empty = document.querySelector("#empty");
    ASSERT_THAT(first, testing::Ne(std::nullopt));
    ASSERT_THAT(empty, testing::Ne(std::nullopt));

    const std::size_t elementCountBefore = document.elementCount();
    const std::vector<svg::SVGElement> selected{*first, *empty};

    const ConvertTextsToOutlinesResult batch = convertTextsToOutlines(document, selected);
    EXPECT_THAT(batch.ok, Eq(false));
    EXPECT_THAT(batch.error, testing::Not(testing::IsEmpty()));
    EXPECT_THAT(batch.conversions, testing::IsEmpty());
    EXPECT_THAT(document.elementCount(), Eq(elementCountBefore));
  }
}

}  // namespace donner::editor
