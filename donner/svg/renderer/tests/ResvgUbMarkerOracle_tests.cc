#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <string_view>

#include "donner/base/ParseWarningSink.h"
#include "donner/base/tests/Runfiles.h"
#include "donner/editor/tests/BitmapGoldenCompare.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/parser/SVGParser.h"
#include "donner/svg/renderer/tests/ImageComparisonTestFixture.h"
#include "donner/svg/renderer/tests/RendererTestBackend.h"
#include "donner/svg/resources/SandboxedFileResourceLoader.h"

namespace donner::svg {
namespace {

std::filesystem::path ResvgRootDir() {
  return Runfiles::instance().Rlocation("third_party/resvg-test-suite");
}

std::filesystem::path ResvgTestsDir() {
  return Runfiles::instance().Rlocation("third_party/resvg-test-suite/tests");
}

std::filesystem::path ResvgFontsDir() {
  return Runfiles::instance().Rlocation("third_party/resvg-test-suite/fonts");
}

std::string ReadFileOrFail(const std::filesystem::path& path) {
  std::ifstream file(path, std::ios::binary);
  if (!file.is_open()) {
    ADD_FAILURE() << "Failed to open " << path;
    return {};
  }
  return std::string(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
}

std::string ReplaceAll(std::string text, std::string_view from, std::string_view to) {
  size_t pos = 0;
  size_t replacements = 0;
  while ((pos = text.find(from, pos)) != std::string::npos) {
    text.replace(pos, from.size(), to);
    pos += to.size();
    ++replacements;
  }
  EXPECT_GT(replacements, 0u) << "Expected substring not found: " << from;
  return text;
}

class ResvgUbMarkerOracleTests : public ImageComparisonTestFixture {
protected:
  RendererBitmap renderCorpusFile(std::string_view relTestPath, Vector2i canvasSize = {200, 200}) {
    const std::filesystem::path resvgRoot = ResvgRootDir();
    const std::filesystem::path fullPath = ResvgTestsDir() / relTestPath;
    SVGDocument document = loadSVG(fullPath.c_str(), resvgRoot);
    RegisterFontsFromDirectoryForTesting(document, ResvgFontsDir());
    document.setCanvasSize(canvasSize.x, canvasSize.y);
    return RenderDocumentWithBackend(document, ActiveRendererBackend());
  }

  RendererBitmap renderInlineWithResvgEnv(std::string_view svgSource,
                                          std::string_view virtualRelTestPath,
                                          Vector2i canvasSize = {200, 200}) {
    const std::filesystem::path resvgRoot = ResvgRootDir();
    const std::filesystem::path fullPath = ResvgTestsDir() / virtualRelTestPath;
    const std::filesystem::path resolvedRoot =
        ResolveRunfilesResourceRootForTesting(resvgRoot, fullPath);

    SVGDocument::Settings settings;
    settings.resourceLoader = std::make_unique<SandboxedFileResourceLoader>(resolvedRoot, fullPath);
    ParseWarningSink warningSink;
    auto maybeResult = parser::SVGParser::ParseSVG(svgSource, warningSink, {}, std::move(settings));
    if (!maybeResult.hasResult()) {
      ADD_FAILURE() << "Failed to parse inline SVG for " << virtualRelTestPath;
      return {};
    }
    SVGDocument document = std::move(maybeResult.result());
    RegisterFontsFromDirectoryForTesting(document, ResvgFontsDir());
    document.setCanvasSize(canvasSize.x, canvasSize.y);
    return RenderDocumentWithBackend(document, ActiveRendererBackend());
  }

  std::string readCorpusText(std::string_view relTestPath) const {
    return ReadFileOrFail(ResvgTestsDir() / relTestPath);
  }
};

constexpr std::string_view kEmptyFrame200 = R"svg(
<svg id="svg1" viewBox="0 0 200 200" xmlns="http://www.w3.org/2000/svg">
  <rect id="frame" x="1" y="1" width="198" height="198" fill="none" stroke="black"/>
</svg>
)svg";

// ---------------------------------------------------------------------------
// 1. feColorMatrix saturate outside 0..1 (Filter Effects 1 section 9.6)
// ---------------------------------------------------------------------------

TEST_F(ResvgUbMarkerOracleTests, FeColorMatrixSaturateLargeCoefficient) {
  // Filter Effects 1 section 9.6 matrix for saturate(s = 99999):
  //   [0.213+0.787s, 0.715-0.715s, 0.072-0.072s, 0, 0]
  //   [0.213-0.213s, 0.715+0.285s, 0.072-0.072s, 0, 0]
  //   [0.213-0.213s, 0.715-0.715s, 0.072+0.928s, 0, 0]
  //   [0, 0, 0, 1, 0]
  const std::string path = "filters/feColorMatrix/type=saturate-with-a-large-coefficient.svg";
  const RendererBitmap actual = renderCorpusFile(path);
  const std::string equivalent = ReplaceAll(
      readCorpusText(path), R"(type="saturate" values="99999")",
      R"(type="matrix" values="78699.426 -71498.57 -7199.856 0 0  -21299.574 28500.43 -7199.856 0 0  -21299.574 -71498.57 92799.144 0 0  0 0 0 1 0")");
  const RendererBitmap expected = renderInlineWithResvgEnv(equivalent, path);
  const std::string identity = ReplaceAll(readCorpusText(path), R"(type="saturate" values="99999")",
                                          R"(type="saturate" values="1")");
  ExpectBitmapsDiffer(actual, renderInlineWithResvgEnv(identity, path),
                      "saturate_large_differs_from_identity");
  editor::tests::CompareBitmapToBitmap(actual, expected, "saturate_large_matches_explicit_matrix",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST_F(ResvgUbMarkerOracleTests, FeColorMatrixSaturateNegativeCoefficient) {
  // Filter Effects 1 section 9.6 matrix for saturate(s = -0.5). The CPU filter backend uses 4-digit
  // ITU-R BT.709 luminance weights (0.2126, 0.7152, 0.0722) whereas the spec table rounds to 3
  // digits (0.213, 0.715, 0.072), shifting entries by <= 0.0006 (<= 1 LSB in 8-bit sRGB).
  const std::string path = "filters/feColorMatrix/type=saturate-with-negative-coefficient.svg";
  const RendererBitmap actual = renderCorpusFile(path);
  const std::string equivalent = ReplaceAll(
      readCorpusText(path), R"(type="saturate" values="-0.5")",
      R"(type="matrix" values="-0.1805 1.0725 0.108 0 0  0.3195 0.5725 0.108 0 0  0.3195 1.0725 -0.392 0 0  0 0 0 1 0")");
  const RendererBitmap expected = renderInlineWithResvgEnv(equivalent, path);
  const std::string zeroSat = ReplaceAll(readCorpusText(path), R"(type="saturate" values="-0.5")",
                                         R"(type="saturate" values="0")");
  ExpectBitmapsDiffer(actual, renderInlineWithResvgEnv(zeroSat, path),
                      "saturate_negative_differs_from_zero");
  editor::tests::CompareBitmapToBitmap(actual, expected,
                                       "saturate_negative_matches_explicit_matrix",
                                       editor::tests::ApprovedPixelToleranceParams(0.01f, 0, true));
}

// ---------------------------------------------------------------------------
// 2. feConvolveMatrix bias (Filter Effects 1 section 9.9)
// ---------------------------------------------------------------------------

TEST_F(ResvgUbMarkerOracleTests, FeConvolveMatrixBiasValues) {
  // Verify the corpus rows bias=-0.5, bias=0.5, and bias=9999 each produce distinct output from
  // bias=0, and that bias=9999 saturates the filter region to opaque white. Also verify the
  // analytic bias contract on an opaque constant fill against feComponentTransfer intercept.
  const std::string biasNegPath = "filters/feConvolveMatrix/bias=-0.5.svg";
  const std::string biasPosPath = "filters/feConvolveMatrix/bias=0.5.svg";
  const std::string biasHugePath = "filters/feConvolveMatrix/bias=9999.svg";

  const RendererBitmap biasNeg = renderCorpusFile(biasNegPath);
  const RendererBitmap biasPos = renderCorpusFile(biasPosPath);
  const RendererBitmap biasHuge = renderCorpusFile(biasHugePath);
  const RendererBitmap biasZero = renderInlineWithResvgEnv(
      ReplaceAll(readCorpusText(biasPosPath), R"(bias="0.5")", R"(bias="0")"), biasPosPath);

  ExpectBitmapsDiffer(biasNeg, biasZero, "convolve_bias_neg_differs_from_zero");
  ExpectBitmapsDiffer(biasPos, biasZero, "convolve_bias_pos_differs_from_zero");
  ExpectBitmapsDiffer(biasHuge, biasZero, "convolve_bias_9999_differs_from_zero");

  // With bias=9999 and preserveAlpha=false, every pixel in the filter region [4,4,192,192]
  // clamps to (255, 255, 255, 255).
  const RendererBitmap whiteFilterRegion = renderInlineWithResvgEnv(
      R"svg(
      <svg id="svg1" viewBox="0 0 200 200" xmlns="http://www.w3.org/2000/svg">
        <rect x="4" y="4" width="192" height="192" fill="white"/>
        <rect id="frame" x="1" y="1" width="198" height="198" fill="none" stroke="black"/>
      </svg>)svg",
      biasHugePath);
  editor::tests::CompareBitmapToBitmap(biasHuge, whiteFilterRegion,
                                       "convolve_bias_9999_saturates_white",
                                       editor::tests::PixelmatchIdentityParams());

  // Analytic contract for bias=-0.5 and bias=0.5 on a uniform opaque input (alpha = 1):
  // convolve(identity kernel, bias=b) == feComponentTransfer linear offset +b.
  for (const std::string_view biasStr : {"-0.5", "0.5"}) {
    std::string convolveSvg = R"svg(
      <svg viewBox="0 0 200 200" xmlns="http://www.w3.org/2000/svg">
        <filter id="f" color-interpolation-filters="sRGB">
          <feConvolveMatrix order="1" kernelMatrix="1" bias="__B__" preserveAlpha="true"/>
        </filter>
        <rect x="20" y="20" width="160" height="160" fill="rgb(128, 128, 128)" filter="url(#f)"/>
      </svg>)svg";
    std::string transferSvg = R"svg(
      <svg viewBox="0 0 200 200" xmlns="http://www.w3.org/2000/svg">
        <filter id="f" color-interpolation-filters="sRGB">
          <feComponentTransfer>
            <feFuncR type="linear" slope="1" intercept="__B__"/>
            <feFuncG type="linear" slope="1" intercept="__B__"/>
            <feFuncB type="linear" slope="1" intercept="__B__"/>
          </feComponentTransfer>
        </filter>
        <rect x="20" y="20" width="160" height="160" fill="rgb(128, 128, 128)" filter="url(#f)"/>
      </svg>)svg";
    convolveSvg = ReplaceAll(convolveSvg, "__B__", biasStr);
    transferSvg = ReplaceAll(transferSvg, "__B__", biasStr);
    editor::tests::CompareBitmapToBitmap(
        renderInlineWithResvgEnv(convolveSvg, biasPosPath),
        renderInlineWithResvgEnv(transferSvg, biasPosPath),
        std::string("convolve_bias_transfer_") + std::string(biasStr),
        editor::tests::PixelmatchIdentityParams());
  }
}

// ---------------------------------------------------------------------------
// 3. Filter list and root filter
// ---------------------------------------------------------------------------

TEST_F(ResvgUbMarkerOracleTests, FilterOnRootSvg) {
  const std::string path = "filters/filter/on-the-root-svg.svg";
  const RendererBitmap actual = renderCorpusFile(path);
  const RendererBitmap expected = renderInlineWithResvgEnv(
      R"svg(
      <svg id="svg1" viewBox="0 0 200 200" xmlns="http://www.w3.org/2000/svg">
        <filter id="filter1">
          <feGaussianBlur stdDeviation="4"/>
        </filter>
        <g filter="url(#filter1)">
          <rect id="rect1" x="20" y="20" width="160" height="160" fill="seagreen"/>
          <rect id="frame" x="1" y="1" width="198" height="198" fill="none" stroke="black"/>
        </g>
      </svg>)svg",
      path);
  const RendererBitmap unfiltered = renderInlineWithResvgEnv(
      ReplaceAll(readCorpusText(path), R"svg( filter="url(#filter1)")svg", ""), path);
  ExpectBitmapsDiffer(actual, unfiltered, "filter_on_root_svg_differs_from_unfiltered");
  editor::tests::CompareBitmapToBitmap(actual, expected, "filter_on_root_svg_matches_group",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST_F(ResvgUbMarkerOracleTests, FilterTwoExactUrls) {
  const std::string path = "filters/filter-functions/two-exact-urls.svg";
  const RendererBitmap actual = renderCorpusFile(path);
  const RendererBitmap expected = renderInlineWithResvgEnv(
      R"svg(
      <svg id="svg1" viewBox="0 0 200 200" xmlns="http://www.w3.org/2000/svg">
        <filter id="filter1">
          <feGaussianBlur stdDeviation="4"/>
        </filter>
        <g filter="url(#filter1)">
          <rect id="rect1" x="20" y="20" width="160" height="160" fill="seagreen"
                filter="url(#filter1)"/>
        </g>
        <rect id="frame" x="1" y="1" width="198" height="198" fill="none" stroke="black"/>
      </svg>)svg",
      path);
  const RendererBitmap singleUrl = renderInlineWithResvgEnv(
      ReplaceAll(readCorpusText(path), R"(url(#filter1) url(#filter1))", R"(url(#filter1))"), path);
  ExpectBitmapsDiffer(actual, singleUrl, "two_exact_urls_differs_from_single");
  editor::tests::CompareBitmapToBitmap(actual, expected, "two_exact_urls_matches_nested_filters",
                                       editor::tests::PixelmatchIdentityParams());
}

// ---------------------------------------------------------------------------
// 4. clip-path on an unsized root
// ---------------------------------------------------------------------------

TEST_F(ResvgUbMarkerOracleTests, ClipPathOnUnsizedRootSvg) {
  const std::string path = "masking/clipPath/on-the-root-svg-without-size.svg";
  const RendererBitmap actual = renderCorpusFile(path);
  const RendererBitmap expected = renderInlineWithResvgEnv(
      R"svg(
      <svg id="svg1" viewBox="0 0 200 200" xmlns="http://www.w3.org/2000/svg">
        <clipPath id="clip1">
          <path id="path1" d="M 100 15 l 50 160 l -130 -100 l 160 0 l -130 100 z"/>
        </clipPath>
        <g clip-path="url(#clip1)">
          <rect id="rect1" x="0" y="0" width="200" height="200" fill="green"/>
          <rect id="frame" x="1" y="1" width="198" height="198" fill="none" stroke="black"/>
        </g>
      </svg>)svg",
      path);
  const RendererBitmap unclipped = renderInlineWithResvgEnv(
      ReplaceAll(readCorpusText(path), R"svg( clip-path="url(#clip1)")svg", ""), path);
  ExpectBitmapsDiffer(actual, unclipped, "clip_on_root_svg_differs_from_unclipped");
  editor::tests::CompareBitmapToBitmap(actual, expected, "clip_on_root_svg_matches_group",
                                       editor::tests::PixelmatchIdentityParams());
}

// ---------------------------------------------------------------------------
// 5. Radial gradients: error values, invalid units, fr=0.5
// ---------------------------------------------------------------------------

TEST_F(ResvgUbMarkerOracleTests, RadialGradientErrorAndDefaultContracts) {
  const RendererBitmap emptyFrame =
      renderInlineWithResvgEnv(kEmptyFrame200, "paint-servers/radialGradient/fr=-1.svg");

  // Negative fr and negative r are invalid and produce no paint.
  editor::tests::CompareBitmapToBitmap(renderCorpusFile("paint-servers/radialGradient/fr=-1.svg"),
                                       emptyFrame, "radial_gradient_negative_fr_no_paint",
                                       editor::tests::PixelmatchIdentityParams());
  editor::tests::CompareBitmapToBitmap(
      renderCorpusFile("paint-servers/radialGradient/negative-r.svg"), emptyFrame,
      "radial_gradient_negative_r_no_paint", editor::tests::PixelmatchIdentityParams());

  // Invalid gradientUnits retains default objectBoundingBox.
  const std::string invalidUnitsPath = "paint-servers/radialGradient/invalid-gradientUnits.svg";
  const RendererBitmap invalidUnits = renderCorpusFile(invalidUnitsPath);
  const RendererBitmap defaultUnits = renderInlineWithResvgEnv(
      ReplaceAll(readCorpusText(invalidUnitsPath), R"( gradientUnits="qwe")", ""),
      invalidUnitsPath);
  ExpectBitmapsDiffer(invalidUnits, emptyFrame, "radial_gradient_invalid_units_nonempty");
  editor::tests::CompareBitmapToBitmap(invalidUnits, defaultUnits,
                                       "radial_gradient_invalid_units_uses_default",
                                       editor::tests::PixelmatchIdentityParams());

  // fr=0.5 with default cx=cy=fx=fy=r=0.5: start circle fully overlaps end circle, so SVG 2
  // draws no gradient, while fr=0.4 paints normally.
  const std::string frHalfPath = "paint-servers/radialGradient/fr=0.5.svg";
  const RendererBitmap frHalf = renderCorpusFile(frHalfPath);
  const RendererBitmap frSmaller = renderInlineWithResvgEnv(
      ReplaceAll(readCorpusText(frHalfPath), R"(fr="0.5")", R"(fr="0.4")"), frHalfPath);
  ExpectBitmapsDiffer(frSmaller, emptyFrame, "radial_gradient_fr_smaller_draws");
  editor::tests::CompareBitmapToBitmap(frHalf, emptyFrame, "radial_gradient_fr_half_draws_nothing",
                                       editor::tests::PixelmatchIdentityParams());
}

// ---------------------------------------------------------------------------
// 6. CSS Color 4 syntax
// ---------------------------------------------------------------------------

TEST_F(ResvgUbMarkerOracleTests, CssColor4SpaceSeparatedRgb) {
  const std::string path = "painting/fill/rgb-int-int-int.svg";
  const RendererBitmap actual = renderCorpusFile(path);
  const RendererBitmap expected = renderInlineWithResvgEnv(
      ReplaceAll(readCorpusText(path), "rgb(0 128 0)", "rgb(0, 128, 0)"), path);
  ExpectBitmapsDiffer(actual, renderInlineWithResvgEnv(kEmptyFrame200, path),
                      "css_color4_rgb_nonempty");
  editor::tests::CompareBitmapToBitmap(actual, expected, "css_color4_rgb_matches_comma_syntax",
                                       editor::tests::PixelmatchIdentityParams());
}

// ---------------------------------------------------------------------------
// 7. Markers on multi-subpath target (SVG 2 section 13.7.2)
// ---------------------------------------------------------------------------

TEST_F(ResvgUbMarkerOracleTests, MarkerTargetWithSubpaths2) {
  const std::string path = "painting/marker/target-with-subpaths-2.svg";
  const RendererBitmap actual = renderCorpusFile(path);
  // Splitting the two-subpath path into two single-subpath paths verifies multi-subpath vertex
  // marker dispatch (marker-start on subpath 1 start only, marker-mid on subpath 1 close and
  // subpath 2 start, marker-end on subpath 2 end only) through the exact same marker pipeline.
  const RendererBitmap expected = renderInlineWithResvgEnv(
      R"svg(
      <svg id="svg1" viewBox="0 0 200 200" xmlns="http://www.w3.org/2000/svg">
        <marker id="marker1" refX="10" refY="10" markerWidth="20" markerHeight="20">
          <path d="M 10 0 16 20 H 4 Z" fill="blue" opacity="0.75"/>
        </marker>
        <marker id="marker2" refX="10" refY="10" markerWidth="20" markerHeight="20">
          <path d="M 10 0 16 20 H 4 Z" fill="lightskyblue" opacity="0.75"/>
        </marker>
        <marker id="marker3" refX="10" refY="10" markerWidth="20" markerHeight="20">
          <path d="M 10 0 16 20 H 4 Z" fill="coral" opacity="0.75"/>
        </marker>
        <path fill="green"
              d="M 140 55 165 135 100 85 H 180 L 115 135 Z M 60 55 85 135 20 85 H 100 L 35 135"/>
        <path fill="none" d="M 140 55 165 135 100 85 H 180 L 115 135 Z"
              marker-start="url(#marker1)" marker-mid="url(#marker2)" marker-end="url(#marker2)"/>
        <path fill="none" d="M 60 55 85 135 20 85 H 100 L 35 135"
              marker-start="url(#marker2)" marker-mid="url(#marker2)" marker-end="url(#marker3)"/>
        <rect id="frame" x="1" y="1" width="198" height="198" fill="none" stroke="black"/>
      </svg>)svg",
      path);
  const RendererBitmap noMarkers = renderInlineWithResvgEnv(
      ReplaceAll(
          readCorpusText(path),
          R"svg(marker-start="url(#marker1)" marker-mid="url(#marker2)" marker-end="url(#marker3)")svg",
          ""),
      path);
  ExpectBitmapsDiffer(actual, noMarkers, "marker_subpaths2_differs_without_markers");
  editor::tests::CompareBitmapToBitmap(actual, expected, "marker_subpaths2_matches_split_subpaths",
                                       editor::tests::PixelmatchIdentityParams());
}

// ---------------------------------------------------------------------------
// 8. Image sizing (SVG 2 fractional dimensions)
// ---------------------------------------------------------------------------

TEST_F(ResvgUbMarkerOracleTests, ImageFloatSizing) {
  const Vector2i kSize80{80, 80};
  const std::string floatPath = "structure/image/float-size.svg";
  const RendererBitmap floatActual = renderCorpusFile(floatPath, kSize80);
  const RendererBitmap floatExpected = renderInlineWithResvgEnv(
      R"svg(
      <svg id="svg1" viewBox="0 0 80 80" xmlns="http://www.w3.org/2000/svg"
           xmlns:xlink="http://www.w3.org/1999/xlink">
        <g transform="translate(8, 8) scale(0.1)">
          <image x="0" y="0" width="645" height="635" xlink:href="../../../resources/image.jpg"/>
        </g>
        <rect id="frame" x="1" y="1" width="78" height="78" fill="none" stroke="black"/>
      </svg>)svg",
      floatPath, kSize80);
  const RendererBitmap floatTruncated = renderInlineWithResvgEnv(
      ReplaceAll(readCorpusText(floatPath), R"(width="64.5" height="63.5")",
                 R"(width="64" height="63")"),
      floatPath, kSize80);
  ExpectBitmapsDiffer(floatActual, floatTruncated, "image_float_size_differs_from_truncated");
  editor::tests::CompareBitmapToBitmap(floatActual, floatExpected,
                                       "image_float_size_matches_scaled",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST_F(ResvgUbMarkerOracleTests, AutoSizedSvgImage) {
  const Vector2i kSize80{80, 80};
  struct Case {
    const char* name;
    const char* corpusPath;
    const char* expectedAttrs;
    const char* wrongFallbackAttrs;
  };
  constexpr std::array<Case, 3> kCases = {{
      {"no_height_on_svg", "structure/image/no-height-on-svg.svg",
       R"(x="8" y="8" width="64" height="64")", R"(x="8" y="8" width="64" height="80")"},
      {"no_width_on_svg", "structure/image/no-width-on-svg.svg",
       R"(x="8" y="8" width="64" height="64")", R"(x="8" y="8" width="80" height="64")"},
      {"no_width_and_height_on_svg", "structure/image/no-width-and-height-on-svg.svg",
       R"(x="8" y="8" width="150" height="150")", R"(x="8" y="8" width="80" height="80")"},
  }};

  for (const Case& item : kCases) {
    SCOPED_TRACE(item.name);
    const RendererBitmap actual = renderCorpusFile(item.corpusPath, kSize80);
    const std::string expectedSvg = std::string(R"svg(
          <svg id="svg1" viewBox="0 0 80 80" xmlns="http://www.w3.org/2000/svg"
               xmlns:xlink="http://www.w3.org/1999/xlink">
            <image id="image1" )svg") +
                                    item.expectedAttrs +
                                    R"svg( xlink:href="../../../resources/image.svg"/>
            <rect id="frame" x="1" y="1" width="78" height="78" fill="none" stroke="black"/>
          </svg>)svg";
    const std::string wrongSvg = std::string(R"svg(
          <svg id="svg1" viewBox="0 0 80 80" xmlns="http://www.w3.org/2000/svg"
               xmlns:xlink="http://www.w3.org/1999/xlink">
            <image id="image1" )svg") +
                                 item.wrongFallbackAttrs +
                                 R"svg( xlink:href="../../../resources/image.svg"/>
            <rect id="frame" x="1" y="1" width="78" height="78" fill="none" stroke="black"/>
          </svg>)svg";
    const RendererBitmap expected = renderInlineWithResvgEnv(expectedSvg, item.corpusPath, kSize80);
    const RendererBitmap wrong = renderInlineWithResvgEnv(wrongSvg, item.corpusPath, kSize80);

    ExpectBitmapsDiffer(actual, wrong, std::string(item.name) + "_differs_from_viewport_fallback");
    editor::tests::CompareBitmapToBitmap(actual, expected, std::string(item.name) + "_matches_spec",
                                         editor::tests::PixelmatchIdentityParams());
  }
}

TEST_F(ResvgUbMarkerOracleTests, SvgAndRasterImageIntrinsicSizingContracts) {
  const std::string anchorPath = "structure/image/external-svg.svg";
  const Vector2i kCanvas{320, 200};
  const auto dataUri = [](std::string_view svg) {
    // Percent-encode minimal characters for a data:image/svg+xml URI.
    std::string out = "data:image/svg+xml,";
    for (char c : svg) {
      if (c == '<') {
        out += "%3C";
      } else if (c == '>') {
        out += "%3E";
      } else if (c == '"') {
        out += "%22";
      } else if (c == '#') {
        out += "%23";
      } else if (c == '%') {
        out += "%25";
      } else if (c == ' ') {
        out += "%20";
      } else {
        out += c;
      }
    }
    return out;
  };

  const std::string childFixed60x40 = dataUri(
      R"(<svg xmlns="http://www.w3.org/2000/svg" width="60" height="40" viewBox="0 0 60 40"><rect width="60" height="40" fill="#c33"/></svg>)");
  const std::string childRatio1x1 = dataUri(
      R"(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100"><rect width="100" height="100" fill="#c33"/></svg>)");
  const std::string childRatio4x1 = dataUri(
      R"(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 400 100"><rect width="400" height="100" fill="#c33"/></svg>)");
  const std::string childUnsized = dataUri(
      R"(<svg xmlns="http://www.w3.org/2000/svg"><rect width="100%" height="100%" fill="#c33"/></svg>)");
  const std::string childWidthOnly80 = dataUri(
      R"(<svg xmlns="http://www.w3.org/2000/svg" width="80"><rect width="100%" height="100%" fill="#c33"/></svg>)");
  const std::string childHeightOnly60 = dataUri(
      R"(<svg xmlns="http://www.w3.org/2000/svg" height="60"><rect width="100%" height="100%" fill="#c33"/></svg>)");
  const std::string childPercentOnly = dataUri(
      R"(<svg xmlns="http://www.w3.org/2000/svg" width="100%" height="100%"><rect width="100%" height="100%" fill="#c33"/></svg>)");

  struct IntrinsicCase {
    const char* name;
    const std::string* href;
    const char* imageAttrs;
    double expectedW;
    double expectedH;
  };
  const std::array<IntrinsicCase, 13> cases = {{
      {"explicit_wh", &childFixed60x40, R"(width="90" height="60")", 90, 60},
      {"fixed_omitted_both", &childFixed60x40, "", 60, 40},
      {"fixed_width_only", &childFixed60x40, R"(width="120")", 120, 80},
      {"fixed_height_only", &childFixed60x40, R"(height="80")", 120, 80},
      {"ratio_1x1_omitted_both", &childRatio1x1, "", 150, 150},
      {"ratio_4x1_omitted_both", &childRatio4x1, "", 300, 75},
      {"ratio_1x1_width_only", &childRatio1x1, R"(width="70")", 70, 70},
      {"ratio_1x1_height_only", &childRatio1x1, R"(height="70")", 70, 70},
      {"unsized_omitted_both", &childUnsized, "", 300, 150},
      {"unsized_width_only", &childUnsized, R"(width="100")", 100, 150},
      {"unsized_height_only", &childUnsized, R"(height="80")", 300, 80},
      {"child_width_only_omitted_both", &childWidthOnly80, "", 80, 150},
      {"child_height_only_omitted_both", &childHeightOnly60, "", 300, 60},
  }};

  for (const IntrinsicCase& item : cases) {
    SCOPED_TRACE(item.name);
    const std::string actualSvg =
        R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="320" height="200" viewBox="0 0 320 200">
          <rect width="320" height="200" fill="white"/>
          <image x="10" y="10" )svg" +
        std::string(item.imageAttrs) + R"( href=")" + *item.href + R"("/></svg>)";
    const std::string expectedSvg =
        R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="320" height="200" viewBox="0 0 320 200">
          <rect width="320" height="200" fill="white"/>
          <rect x="10" y="10" width=")svg" +
        std::to_string(item.expectedW) + R"(" height=")" + std::to_string(item.expectedH) +
        R"(" fill="#c33"/></svg>)";
    editor::tests::CompareBitmapToBitmap(renderInlineWithResvgEnv(actualSvg, anchorPath, kCanvas),
                                         renderInlineWithResvgEnv(expectedSvg, anchorPath, kCanvas),
                                         std::string("svg_intrinsic_") + item.name,
                                         editor::tests::PixelmatchIdentityParams());
  }

  // Percentage-only child root with omitted `<image>` width/height falls back to 300x150,
  // percentage-only child with explicit non-square viewport fills it, degenerate zero-width
  // viewBox falls back to 300x150, and huge `<image>` dimensions clamp without overflow UB.
  {
    const std::string actualSvg =
        R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="320" height="200" viewBox="0 0 320 200">
          <rect width="320" height="200" fill="white"/>
          <image x="10" y="10" href=")svg" +
        childPercentOnly + R"("/></svg>)";
    const std::string expectedSvg =
        R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="320" height="200" viewBox="0 0 320 200">
          <rect width="320" height="200" fill="white"/>
          <rect x="10" y="10" width="300" height="150" fill="#c33"/>
        </svg>)svg";
    editor::tests::CompareBitmapToBitmap(renderInlineWithResvgEnv(actualSvg, anchorPath, kCanvas),
                                         renderInlineWithResvgEnv(expectedSvg, anchorPath, kCanvas),
                                         "svg_intrinsic_percent_child_omitted_both",
                                         editor::tests::PixelmatchIdentityParams());
  }
  {
    const std::string childDegenerateViewBox = dataUri(
        R"(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 0 100"><rect width="100" height="100" fill="#c33"/></svg>)");
    const std::string actualSvg =
        R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="320" height="200" viewBox="0 0 320 200">
          <rect width="320" height="200" fill="white"/>
          <image x="10" y="10" width="120" height="40" href=")svg" +
        childPercentOnly + R"("/>
          <image x="10" y="70" width="0" height="40" href=")" +
        childFixed60x40 + R"("/>
          <image x="10" y="120" href=")" +
        childDegenerateViewBox + R"("/></svg>)";
    const std::string expectedSvg =
        R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="320" height="200" viewBox="0 0 320 200">
          <rect width="320" height="200" fill="white"/>
          <rect x="10" y="10" width="120" height="40" fill="#c33"/>
        </svg>)svg";
    editor::tests::CompareBitmapToBitmap(renderInlineWithResvgEnv(actualSvg, anchorPath, kCanvas),
                                         renderInlineWithResvgEnv(expectedSvg, anchorPath, kCanvas),
                                         "svg_intrinsic_percent_child_zero_width_and_degenerate_vb",
                                         editor::tests::PixelmatchIdentityParams());
  }
  {
    // Extreme viewport bounds must clamp safely without float-cast-overflow UB.
    const std::string hugeSvg =
        R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64" viewBox="0 0 64 64">
          <rect width="64" height="64" fill="white"/>
          <image x="0" y="0" width="1e20" height="1e20" href=")svg" +
        childUnsized + R"("/></svg>)";
    const RendererBitmap rendered = renderInlineWithResvgEnv(hugeSvg, anchorPath, Vector2i(64, 64));
    EXPECT_EQ(rendered.dimensions, Vector2i(64, 64));
  }

  // Shared cached SVG child rendered at two different non-square viewports in the same document.
  {
    const std::string actualSvg =
        R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="320" height="200" viewBox="0 0 320 200">
          <rect width="320" height="200" fill="white"/>
          <image x="10" y="10" width="120" height="40" href=")svg" +
        childUnsized + R"("/>
          <image x="160" y="10" width="40" height="120" href=")" +
        childUnsized + R"("/></svg>)";
    const std::string expectedSvg =
        R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="320" height="200" viewBox="0 0 320 200">
          <rect width="320" height="200" fill="white"/>
          <rect x="10" y="10" width="120" height="40" fill="#c33"/>
          <rect x="160" y="10" width="40" height="120" fill="#c33"/>
        </svg>)svg";
    editor::tests::CompareBitmapToBitmap(renderInlineWithResvgEnv(actualSvg, anchorPath, kCanvas),
                                         renderInlineWithResvgEnv(expectedSvg, anchorPath, kCanvas),
                                         "svg_intrinsic_shared_child_per_occurrence_viewports",
                                         editor::tests::PixelmatchIdentityParams());
  }

  // Non-square percentage-axis controls for both SVG and raster images on a 200x100 viewport:
  // `height="50%"` resolves against Y (50px -> 50x50 for 1:1 image), `width="50%"` resolves
  // against X (100px -> 100x100 for 1:1 image).
  const Vector2i kNonSquare{200, 100};
  {
    const std::string actualSvg =
        R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="200" height="100" viewBox="0 0 200 100">
          <rect width="200" height="100" fill="white"/>
          <image x="0" y="0" height="50%" href=")svg" +
        childRatio1x1 + R"("/>
          <image x="80" y="0" width="50%" href=")" +
        childRatio1x1 + R"("/></svg>)";
    const std::string expectedSvg =
        R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="200" height="100" viewBox="0 0 200 100">
          <rect width="200" height="100" fill="white"/>
          <rect x="0" y="0" width="50" height="50" fill="#c33"/>
          <rect x="80" y="0" width="100" height="100" fill="#c33"/>
        </svg>)svg";
    editor::tests::CompareBitmapToBitmap(
        renderInlineWithResvgEnv(actualSvg, anchorPath, kNonSquare),
        renderInlineWithResvgEnv(expectedSvg, anchorPath, kNonSquare),
        "svg_percentage_axis_non_square", editor::tests::PixelmatchIdentityParams());
  }
  {
    // 1x1 red PNG raster control (1:1 aspect ratio).
    constexpr const char* kRed1x1Png =
        "data:image/png;base64,"
        "iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR42mP8z8DwHwAFBQIAX8jx0gAAAABJRU5Erk"
        "Jggg==";
    const std::string actualSvg =
        std::string(
            R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="200" height="100" viewBox="0 0 200 100">
              <rect width="200" height="100" fill="white"/>
              <image x="0" y="0" height="50%" href=")svg") +
        kRed1x1Png + R"("/>
              <image x="80" y="0" width="50%" href=")" +
        kRed1x1Png + R"("/></svg>)";
    const std::string expectedSvg =
        std::string(
            R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="200" height="100" viewBox="0 0 200 100">
              <rect width="200" height="100" fill="white"/>
              <image x="0" y="0" width="50" height="50" href=")svg") +
        kRed1x1Png + R"("/>
              <image x="80" y="0" width="100" height="100" href=")" +
        kRed1x1Png + R"("/></svg>)";
    editor::tests::CompareBitmapToBitmap(
        renderInlineWithResvgEnv(actualSvg, anchorPath, kNonSquare),
        renderInlineWithResvgEnv(expectedSvg, anchorPath, kNonSquare),
        "raster_percentage_axis_non_square", editor::tests::PixelmatchIdentityParams());
  }
}

// ---------------------------------------------------------------------------
// 9. References and IDs (SVG 2 section 5.11.2, CSS FuncIRI whitespace)
// ---------------------------------------------------------------------------

TEST_F(ResvgUbMarkerOracleTests, FuncIriAndIdResolution) {
  const RendererBitmap emptyFrame =
      renderInlineWithResvgEnv(kEmptyFrame200, "structure/svg/funcIRI-parsing.svg");

  const std::string wsPath = "structure/svg/funcIRI-parsing.svg";
  const RendererBitmap wsActual = renderCorpusFile(wsPath);
  const RendererBitmap wsExpected = renderInlineWithResvgEnv(
      ReplaceAll(readCorpusText(wsPath), "  url(  #lg1   )  ", "url(#lg1)"), wsPath);
  ExpectBitmapsDiffer(wsActual, emptyFrame, "funciri_whitespace_nonempty");
  editor::tests::CompareBitmapToBitmap(wsActual, wsExpected, "funciri_whitespace_matches_compact",
                                       editor::tests::PixelmatchIdentityParams());

  const std::string digitGradPath = "structure/svg/funcIRI-with-invalid-characters.svg";
  const RendererBitmap digitGradActual = renderCorpusFile(digitGradPath);
  const RendererBitmap digitGradExpected = renderInlineWithResvgEnv(
      ReplaceAll(ReplaceAll(readCorpusText(digitGradPath), R"(id="0-1")", R"(id="lg1")"),
                 "url(#0-1)", "url(#lg1)"),
      digitGradPath);
  ExpectBitmapsDiffer(digitGradActual, emptyFrame, "funciri_digit_id_nonempty");
  editor::tests::CompareBitmapToBitmap(digitGradActual, digitGradExpected,
                                       "funciri_digit_id_matches_ascii",
                                       editor::tests::PixelmatchIdentityParams());

  const std::string digitUsePath = "structure/svg/invalid-id-attribute-1.svg";
  const RendererBitmap digitUseActual = renderCorpusFile(digitUsePath);
  const RendererBitmap digitUseExpected = renderInlineWithResvgEnv(
      ReplaceAll(ReplaceAll(readCorpusText(digitUsePath), R"(id="1")", R"(id="r1")"),
                 R"(xlink:href="#1")", R"(xlink:href="#r1")"),
      digitUsePath);
  ExpectBitmapsDiffer(digitUseActual, emptyFrame, "use_digit_id_nonempty");
  editor::tests::CompareBitmapToBitmap(digitUseActual, digitUseExpected,
                                       "use_digit_id_matches_ascii",
                                       editor::tests::PixelmatchIdentityParams());

  const std::string cyrillicUsePath = "structure/svg/invalid-id-attribute-2.svg";
  const RendererBitmap cyrillicUseActual = renderCorpusFile(cyrillicUsePath);
  const std::string cyrillicId = "\xD1\x82\xD0\xB5\xD1\x81\xD1\x82";
  const RendererBitmap cyrillicUseExpected = renderInlineWithResvgEnv(
      ReplaceAll(ReplaceAll(readCorpusText(cyrillicUsePath),
                            std::string(R"(id=")") + cyrillicId + R"(")", R"(id="r1")"),
                 std::string(R"(xlink:href="#)") + cyrillicId + R"(")", R"(xlink:href="#r1")"),
      cyrillicUsePath);
  ExpectBitmapsDiffer(cyrillicUseActual, emptyFrame, "use_cyrillic_id_nonempty");
  editor::tests::CompareBitmapToBitmap(cyrillicUseActual, cyrillicUseExpected,
                                       "use_cyrillic_id_matches_ascii",
                                       editor::tests::PixelmatchIdentityParams());
}

// ---------------------------------------------------------------------------
// 10. alignment-baseline values (CSS Inline 3 section 4.2.2)
// ---------------------------------------------------------------------------

TEST_F(ResvgUbMarkerOracleTests, AlignmentBaselineContracts) {
  const std::string afterEdgePath = "text/alignment-baseline/after-edge.svg";
  const std::string baselinePath = "text/alignment-baseline/baseline.svg";
  const std::string ideographicPath = "text/alignment-baseline/ideographic.svg";
  const std::string textAfterEdgePath = "text/alignment-baseline/text-after-edge.svg";

  const RendererBitmap defaultBaseline = renderInlineWithResvgEnv(
      ReplaceAll(readCorpusText(afterEdgePath), R"(alignment-baseline="after-edge")", ""),
      afterEdgePath);
  const RendererBitmap alphabeticBaseline = renderInlineWithResvgEnv(
      ReplaceAll(readCorpusText(baselinePath), R"(alignment-baseline="baseline")",
                 R"(alignment-baseline="alphabetic")"),
      baselinePath);
  const RendererBitmap textBottomBaseline = renderInlineWithResvgEnv(
      ReplaceAll(readCorpusText(textAfterEdgePath), R"(alignment-baseline="text-after-edge")",
                 R"(alignment-baseline="text-bottom")"),
      textAfterEdgePath);
  const RendererBitmap dominantIdeographic = renderInlineWithResvgEnv(
      ReplaceAll(readCorpusText(ideographicPath), R"(alignment-baseline="ideographic")",
                 R"(dominant-baseline="ideographic")"),
      ideographicPath);

  ExpectBitmapsDiffer(defaultBaseline, renderInlineWithResvgEnv(kEmptyFrame200, afterEdgePath),
                      "alignment_baseline_renders_text");

  // SVG 1.1 after-edge aliases text-bottom (matching resvg and Chrome).
  const RendererBitmap afterEdgeActual = renderCorpusFile(afterEdgePath);
  ExpectBitmapsDiffer(afterEdgeActual, defaultBaseline, "alignment_baseline_after_edge_shifts");
  editor::tests::CompareBitmapToBitmap(afterEdgeActual, textBottomBaseline,
                                       "alignment_baseline_after_edge_matches_text_bottom",
                                       editor::tests::PixelmatchIdentityParams());
  // baseline -> alphabetic in horizontal Latin text.
  editor::tests::CompareBitmapToBitmap(renderCorpusFile(baselinePath), alphabeticBaseline,
                                       "alignment_baseline_baseline_matches_alphabetic",
                                       editor::tests::PixelmatchIdentityParams());
  // text-after-edge maps to text-bottom (CSS Inline 3 section 4.2.2.1).
  const RendererBitmap textAfterEdgeActual = renderCorpusFile(textAfterEdgePath);
  ExpectBitmapsDiffer(textAfterEdgeActual, defaultBaseline,
                      "alignment_baseline_text_after_edge_shifts");
  editor::tests::CompareBitmapToBitmap(textAfterEdgeActual, textBottomBaseline,
                                       "alignment_baseline_text_after_edge_matches_text_bottom",
                                       editor::tests::PixelmatchIdentityParams());
  // ideographic matches dominant-baseline="ideographic" and differs from alphabetic.
  const RendererBitmap ideographicActual = renderCorpusFile(ideographicPath);
  ExpectBitmapsDiffer(ideographicActual, defaultBaseline, "alignment_baseline_ideographic_shifts");
  editor::tests::CompareBitmapToBitmap(ideographicActual, dominantIdeographic,
                                       "alignment_baseline_ideographic_matches_dominant",
                                       editor::tests::PixelmatchIdentityParams());
}

// ---------------------------------------------------------------------------
// 11. font-size validity (CSS Fonts 4 / SVG 2 Types section 4.2)
// ---------------------------------------------------------------------------

TEST_F(ResvgUbMarkerOracleTests, FontSizeNegativeFallsBackToMedium) {
  const std::string path = "text/font-size/negative-size.svg";
  const RendererBitmap actual = renderCorpusFile(path);
  const RendererBitmap mediumExpected = renderInlineWithResvgEnv(
      ReplaceAll(readCorpusText(path), R"(font-size="-50")", R"(font-size="medium")"), path);
  const RendererBitmap largeSize = renderInlineWithResvgEnv(
      ReplaceAll(readCorpusText(path), R"(font-size="-50")", R"(font-size="50")"), path);
  ExpectBitmapsDiffer(actual, largeSize, "negative_font_size_differs_from_50");
  editor::tests::CompareBitmapToBitmap(actual, mediumExpected, "negative_font_size_matches_medium",
                                       editor::tests::PixelmatchIdentityParams());
}

// ---------------------------------------------------------------------------
// 12. Text on a path and vertical text (SVG 2 / CSS Writing Modes 3)
// ---------------------------------------------------------------------------

TEST_F(ResvgUbMarkerOracleTests, TextPathAndVerticalRotateContracts) {
  // textPath/complex.svg: writing-mode="tb" aliases vertical-rl and depends on startOffset.
  const std::string complexPath = "text/textPath/complex.svg";
  const RendererBitmap complexActual = renderCorpusFile(complexPath);
  const RendererBitmap complexVerticalRl =
      renderInlineWithResvgEnv(ReplaceAll(readCorpusText(complexPath), R"(writing-mode="tb")",
                                          R"(writing-mode="vertical-rl")"),
                               complexPath);
  const RendererBitmap complexNoOffset = renderInlineWithResvgEnv(
      ReplaceAll(readCorpusText(complexPath), R"( startOffset="-10")", ""), complexPath);
  ExpectBitmapsDiffer(complexActual, complexNoOffset, "textpath_complex_uses_startoffset");
  editor::tests::CompareBitmapToBitmap(complexActual, complexVerticalRl,
                                       "textpath_complex_tb_matches_vertical_rl",
                                       editor::tests::PixelmatchIdentityParams());

  // textPath/with-baseline-shift-and-rotate.svg: baseline-shift and rotate on textPath match
  // applying them via an inner tspan, and both visibly alter output.
  const std::string shiftRotPath = "text/textPath/with-baseline-shift-and-rotate.svg";
  const RendererBitmap shiftRotActual = renderCorpusFile(shiftRotPath);
  const RendererBitmap shiftRotTspan = renderInlineWithResvgEnv(
      R"svg(
      <svg id="svg1" viewBox="0 0 200 200" xmlns="http://www.w3.org/2000/svg"
           xmlns:xlink="http://www.w3.org/1999/xlink">
        <path id="pathForText1" d="M 40 130 L 100 40 L 160 130 Z" fill="none" stroke="gray"/>
        <text id="text1" font-family="Noto Sans" font-size="24">
          <textPath id="textPath1" xlink:href="#pathForText1"><tspan rotate="30" baseline-shift="10">
            abcdefghijklmnopqrstuvwxyz
          </tspan></textPath>
        </text>
        <rect id="frame" x="1" y="1" width="198" height="198" fill="none" stroke="black"/>
      </svg>)svg",
      shiftRotPath);
  const RendererBitmap noShiftNoRot = renderInlineWithResvgEnv(
      ReplaceAll(ReplaceAll(readCorpusText(shiftRotPath), R"( rotate="30")", ""),
                 R"( baseline-shift="10")", ""),
      shiftRotPath);
  ExpectBitmapsDiffer(shiftRotActual, noShiftNoRot, "textpath_shift_rotate_differs_from_plain");
  editor::tests::CompareBitmapToBitmap(shiftRotActual, shiftRotTspan,
                                       "textpath_shift_rotate_matches_tspan",
                                       editor::tests::PixelmatchIdentityParams());

  // writing-mode/tb-with-rotate.svg: writing-mode="tb" matches vertical-rl and rotate="-45"
  // differs from rotate="0".
  const std::string tbRotPath = "text/writing-mode/tb-with-rotate.svg";
  const RendererBitmap tbRotActual = renderCorpusFile(tbRotPath);
  const RendererBitmap tbRotVerticalRl =
      renderInlineWithResvgEnv(ReplaceAll(readCorpusText(tbRotPath), R"(writing-mode="tb")",
                                          R"(writing-mode="vertical-rl")"),
                               tbRotPath);
  const RendererBitmap tbNoRot = renderInlineWithResvgEnv(
      ReplaceAll(readCorpusText(tbRotPath), R"( rotate="-45")", ""), tbRotPath);
  ExpectBitmapsDiffer(tbRotActual, tbNoRot, "tb_with_rotate_differs_from_unrotated");
  editor::tests::CompareBitmapToBitmap(tbRotActual, tbRotVerticalRl,
                                       "tb_with_rotate_matches_vertical_rl",
                                       editor::tests::PixelmatchIdentityParams());
}

// ---------------------------------------------------------------------------
// 13. Filter FillPaint and StrokePaint inputs (Filter Effects 1 section 9.2)
// ---------------------------------------------------------------------------

TEST_F(ResvgUbMarkerOracleTests, FilterFillAndStrokePaint) {
  // 1. Solid FillPaint fills the default filter region (28, 28, 144x144 for circle r=60 at 100,100)
  // rather than rasterizing the target circle geometry.
  const std::string fillPath = "filters/filter/in=FillPaint.svg";
  const RendererBitmap fillActual = renderCorpusFile(fillPath);
  const RendererBitmap fillExpected = renderInlineWithResvgEnv(
      R"svg(
      <svg id="svg1" viewBox="0 0 200 200" xmlns="http://www.w3.org/2000/svg">
        <filter id="filter1" filterUnits="userSpaceOnUse" x="28" y="28" width="144" height="144">
          <feGaussianBlur stdDeviation="4"/>
        </filter>
        <rect x="28" y="28" width="144" height="144" fill="seagreen" filter="url(#filter1)"/>
        <rect id="frame" x="1" y="1" width="198" height="198" fill="none" stroke="black"/>
      </svg>)svg",
      fillPath);
  const RendererBitmap fillSourceGraphic = renderInlineWithResvgEnv(
      ReplaceAll(readCorpusText(fillPath), R"(in="FillPaint")", R"(in="SourceGraphic")"), fillPath);
  ExpectBitmapsDiffer(fillActual, fillSourceGraphic, "fill_paint_differs_from_source_graphic");
  editor::tests::CompareBitmapToBitmap(fillActual, fillExpected, "fill_paint_matches_filter_region",
                                       editor::tests::PixelmatchIdentityParams());

  // 2. Solid StrokePaint fills the default filter region with the target element's stroke paint.
  const std::string strokePath = "filters/filter/in=StrokePaint.svg";
  const RendererBitmap strokeActual = renderCorpusFile(strokePath);
  const RendererBitmap strokeExpected = renderInlineWithResvgEnv(
      R"svg(
      <svg id="svg1" viewBox="0 0 200 200" xmlns="http://www.w3.org/2000/svg">
        <filter id="filter1" filterUnits="userSpaceOnUse" x="28" y="28" width="144" height="144">
          <feGaussianBlur stdDeviation="2"/>
        </filter>
        <rect x="28" y="28" width="144" height="144" fill="seagreen" filter="url(#filter1)"/>
        <rect id="frame" x="1" y="1" width="198" height="198" fill="none" stroke="black"/>
      </svg>)svg",
      strokePath);
  const RendererBitmap strokeSourceGraphic = renderInlineWithResvgEnv(
      ReplaceAll(readCorpusText(strokePath), R"(in="StrokePaint")", R"(in="SourceGraphic")"),
      strokePath);
  ExpectBitmapsDiffer(strokeActual, strokeSourceGraphic,
                      "stroke_paint_differs_from_source_graphic");
  editor::tests::CompareBitmapToBitmap(strokeActual, strokeExpected,
                                       "stroke_paint_matches_filter_region",
                                       editor::tests::PixelmatchIdentityParams());

  // 3. FillPaint with objectBoundingBox linearGradient resolves gradient coordinates against the
  // target circle's bounding box (40..160) while filling the filter region (28..172).
  const std::string gradPath = "filters/filter/in=FillPaint-with-gradient.svg";
  const RendererBitmap gradActual = renderCorpusFile(gradPath);
  const RendererBitmap gradExpected = renderInlineWithResvgEnv(
      R"svg(
      <svg id="svg1" viewBox="0 0 200 200" xmlns="http://www.w3.org/2000/svg">
        <linearGradient id="lg1" gradientUnits="userSpaceOnUse" x1="40" y1="40" x2="160" y2="40">
          <stop offset="0" stop-color="white"/>
          <stop offset="1" stop-color="seagreen"/>
        </linearGradient>
        <filter id="filter1" filterUnits="userSpaceOnUse" x="28" y="28" width="144" height="144">
          <feGaussianBlur stdDeviation="4"/>
        </filter>
        <rect x="28" y="28" width="144" height="144" fill="url(#lg1)" filter="url(#filter1)"/>
        <rect id="frame" x="1" y="1" width="198" height="198" fill="none" stroke="black"/>
      </svg>)svg",
      gradPath);
  const RendererBitmap gradSourceGraphic = renderInlineWithResvgEnv(
      ReplaceAll(readCorpusText(gradPath), R"(in="FillPaint")", R"(in="SourceGraphic")"), gradPath);
  ExpectBitmapsDiffer(gradActual, gradSourceGraphic,
                      "fill_paint_gradient_differs_from_source_graphic");
  // WORKAROUND: #2937 objectBoundingBox maps [0, 1] through Scale(120) * Translate(40) whose
  // 32-bit float inverse (-40.0f / 120.0f) differs from userSpaceOnUse (x - 40.0f) / 120.0f by
  // <= 1e-7, flipping exact .5 blue-channel rounding boundaries (168 / 120 = 7 / 5) by <= 2 LSB
  // after linearRGB Gaussian blur. Subcase 8 verifies exact bit identity without Gaussian blur.
  editor::tests::CompareBitmapToBitmap(gradActual, gradExpected,
                                       "fill_paint_gradient_matches_filter_region",
                                       editor::tests::ApprovedPixelToleranceParams(0.01f, 0, true));

  // 4. FillPaint with pattern fills the filter region with the target's pattern.
  const std::string patPath = "filters/filter/in=FillPaint-with-pattern.svg";
  const RendererBitmap patActual = renderCorpusFile(patPath);
  const RendererBitmap patExpected = renderInlineWithResvgEnv(
      R"svg(
      <svg id="svg1" viewBox="0 0 200 200" xmlns="http://www.w3.org/2000/svg">
        <pattern id="patt1" patternUnits="userSpaceOnUse" width="20" height="20">
          <rect id="rect1" x="0" y="0" width="10" height="10" fill="grey"/>
          <rect id="rect2" x="10" y="10" width="10" height="10" fill="seagreen"/>
        </pattern>
        <filter id="filter1" filterUnits="userSpaceOnUse" x="28" y="28" width="144" height="144">
          <feGaussianBlur stdDeviation="1"/>
        </filter>
        <rect x="28" y="28" width="144" height="144" fill="url(#patt1)" filter="url(#filter1)"/>
        <rect id="frame" x="1" y="1" width="198" height="198" fill="none" stroke="black"/>
      </svg>)svg",
      patPath);
  editor::tests::CompareBitmapToBitmap(patActual, patExpected,
                                       "fill_paint_pattern_matches_filter_region",
                                       editor::tests::PixelmatchIdentityParams());

  // 5. FillPaint with target on <g> resolves the group's own fill across the group's filter region.
  const std::string targetOnGPath = "filters/filter/in=FillPaint-with-target-on-g.svg";
  editor::tests::CompareBitmapToBitmap(renderCorpusFile(targetOnGPath), patExpected,
                                       "fill_paint_target_on_g_matches_pattern_region",
                                       editor::tests::PixelmatchIdentityParams());

  // 6. FillPaint on <g> without children resolves the group's pattern across its userSpaceOnUse
  // filter region (20, 20, 160x160).
  const std::string emptyGPath = "filters/filter/in=FillPaint-on-g-without-children.svg";
  const RendererBitmap emptyGActual = renderCorpusFile(emptyGPath);
  const RendererBitmap emptyGExpected = renderInlineWithResvgEnv(
      R"svg(
      <svg id="svg1" viewBox="0 0 200 200" xmlns="http://www.w3.org/2000/svg">
        <pattern id="patt1" patternUnits="userSpaceOnUse" width="20" height="20">
          <rect id="rect1" x="0" y="0" width="10" height="10" fill="grey"/>
          <rect id="rect2" x="10" y="10" width="10" height="10" fill="green"/>
        </pattern>
        <filter id="filter1" filterUnits="userSpaceOnUse" x="20" y="20" width="160" height="160">
          <feGaussianBlur stdDeviation="1"/>
        </filter>
        <rect x="20" y="20" width="160" height="160" fill="url(#patt1)" filter="url(#filter1)"/>
        <rect id="frame" x="1" y="1" width="198" height="198" fill="none" stroke="black"/>
      </svg>)svg",
      emptyGPath);
  const RendererBitmap emptyFrame = renderInlineWithResvgEnv(kEmptyFrame200, emptyGPath);
  ExpectBitmapsDiffer(emptyGActual, emptyFrame, "fill_paint_empty_g_is_not_blank");
  editor::tests::CompareBitmapToBitmap(emptyGActual, emptyGExpected,
                                       "fill_paint_empty_g_matches_filter_region",
                                       editor::tests::PixelmatchIdentityParams());

  // 7. Pattern resolved on a filtered <g> for FillPaint must not leak onto a child with solid fill.
  const RendererBitmap groupChildActual = renderInlineWithResvgEnv(
      R"svg(
      <svg viewBox="0 0 200 200" xmlns="http://www.w3.org/2000/svg">
        <pattern id="patt1" patternUnits="userSpaceOnUse" width="20" height="20">
          <rect x="0" y="0" width="20" height="20" fill="blue"/>
        </pattern>
        <filter id="filter1" filterUnits="userSpaceOnUse" x="20" y="20" width="160" height="160">
          <feMerge>
            <feMergeNode in="FillPaint"/>
            <feMergeNode in="SourceGraphic"/>
          </feMerge>
        </filter>
        <g fill="url(#patt1)" filter="url(#filter1)">
          <rect x="60" y="60" width="80" height="80" fill="red"/>
        </g>
      </svg>)svg",
      targetOnGPath);
  const RendererBitmap groupChildExpected = renderInlineWithResvgEnv(
      R"svg(
      <svg viewBox="0 0 200 200" xmlns="http://www.w3.org/2000/svg">
        <rect x="20" y="20" width="160" height="160" fill="blue"/>
        <rect x="60" y="60" width="80" height="80" fill="red"/>
      </svg>)svg",
      targetOnGPath);
  editor::tests::CompareBitmapToBitmap(groupChildActual, groupChildExpected,
                                       "fill_paint_group_pattern_does_not_leak_to_child",
                                       editor::tests::PixelmatchIdentityParams());

  // 8. objectBoundingBox gradient in FillPaint still resolves against the target element's
  // bounding box when both filterUnits and primitiveUnits are userSpaceOnUse.
  const RendererBitmap userSpaceGradActual = renderInlineWithResvgEnv(
      R"svg(
      <svg viewBox="0 0 200 200" xmlns="http://www.w3.org/2000/svg">
        <linearGradient id="lg1">
          <stop offset="0" stop-color="white"/>
          <stop offset="1" stop-color="seagreen"/>
        </linearGradient>
        <filter id="filter1" filterUnits="userSpaceOnUse" primitiveUnits="userSpaceOnUse"
                x="20" y="20" width="160" height="160">
          <feOffset in="FillPaint"/>
        </filter>
        <rect x="60" y="60" width="80" height="80" fill="url(#lg1)" filter="url(#filter1)"/>
      </svg>)svg",
      gradPath);
  const RendererBitmap userSpaceGradExpected = renderInlineWithResvgEnv(
      R"svg(
      <svg viewBox="0 0 200 200" xmlns="http://www.w3.org/2000/svg">
        <linearGradient id="lg1" gradientUnits="userSpaceOnUse" x1="60" y1="60" x2="140" y2="60">
          <stop offset="0" stop-color="white"/>
          <stop offset="1" stop-color="seagreen"/>
        </linearGradient>
        <rect x="20" y="20" width="160" height="160" fill="url(#lg1)"/>
      </svg>)svg",
      gradPath);
  editor::tests::CompareBitmapToBitmap(userSpaceGradActual, userSpaceGradExpected,
                                       "fill_paint_obb_gradient_with_userspace_filter_units",
                                       editor::tests::PixelmatchIdentityParams());

  // 9. Degenerate (width=0) child pattern must not inherit a filtered ancestor <g>'s staged
  // pattern tile.
  const RendererBitmap degenerateChildActual = renderInlineWithResvgEnv(
      R"svg(
      <svg viewBox="0 0 200 200" xmlns="http://www.w3.org/2000/svg">
        <pattern id="patt1" patternUnits="userSpaceOnUse" width="20" height="20">
          <rect x="0" y="0" width="20" height="20" fill="blue"/>
        </pattern>
        <pattern id="patt2" patternUnits="userSpaceOnUse" width="0" height="20">
          <rect x="0" y="0" width="20" height="20" fill="red"/>
        </pattern>
        <filter id="filter1" filterUnits="userSpaceOnUse" x="20" y="20" width="160" height="160">
          <feMerge>
            <feMergeNode in="FillPaint"/>
            <feMergeNode in="SourceGraphic"/>
          </feMerge>
        </filter>
        <g fill="url(#patt1)" filter="url(#filter1)">
          <rect x="60" y="60" width="80" height="80" fill="url(#patt2) green"/>
        </g>
      </svg>)svg",
      targetOnGPath);
  const RendererBitmap degenerateChildExpected = renderInlineWithResvgEnv(
      R"svg(
      <svg viewBox="0 0 200 200" xmlns="http://www.w3.org/2000/svg">
        <rect x="20" y="20" width="160" height="160" fill="blue"/>
        <rect x="60" y="60" width="80" height="80" fill="green"/>
      </svg>)svg",
      targetOnGPath);
  editor::tests::CompareBitmapToBitmap(degenerateChildActual, degenerateChildExpected,
                                       "fill_paint_degenerate_child_pattern_does_not_inherit_group",
                                       editor::tests::PixelmatchIdentityParams());
}

TEST_F(ResvgUbMarkerOracleTests, TransformOnRootAndNestedSvgWithViewBoxAndClip) {
  const std::string anchorPath = "structure/svg/transform.svg";
  const Vector2i kSize200{200, 200};

  // 1. Root `<svg>` with `viewBox` + `transform`: transform applies outside the viewBox mapping
  // (SVG 2 section 8.6), so `translate(20, 10)` shifts by 20x10 viewport px, not 40x20.
  {
    const RendererBitmap actual = renderInlineWithResvgEnv(
        R"svg(
        <svg xmlns="http://www.w3.org/2000/svg" width="200" height="200" viewBox="0 0 100 100"
             transform="translate(20, 10)">
          <rect x="0" y="0" width="50" height="50" fill="green"/>
        </svg>)svg",
        anchorPath, kSize200);
    const RendererBitmap expected = renderInlineWithResvgEnv(
        R"svg(
        <svg xmlns="http://www.w3.org/2000/svg" width="200" height="200" viewBox="0 0 200 200">
          <g transform="translate(20, 10)">
            <rect x="0" y="0" width="100" height="100" fill="green"/>
          </g>
        </svg>)svg",
        anchorPath, kSize200);
    const RendererBitmap wrongInnerOrder = renderInlineWithResvgEnv(
        R"svg(
        <svg xmlns="http://www.w3.org/2000/svg" width="200" height="200" viewBox="0 0 200 200">
          <rect x="40" y="20" width="100" height="100" fill="green"/>
        </svg>)svg",
        anchorPath, kSize200);
    ExpectBitmapsDiffer(actual, wrongInnerOrder, "root_svg_transform_differs_from_viewbox_space");
    editor::tests::CompareBitmapToBitmap(actual, expected, "root_svg_transform_with_viewbox",
                                         editor::tests::PixelmatchIdentityParams());
  }

  // 2. Root `<svg>` with non-zero `viewBox` + `transform` + `transform-origin` (both default
  // 50% 50% and explicit CSS `transform-origin`).
  {
    const RendererBitmap actual = renderInlineWithResvgEnv(
        R"svg(
        <svg xmlns="http://www.w3.org/2000/svg" width="200" height="200" viewBox="50 60 100 100"
             style="transform-origin: 50% 50%; transform: rotate(90deg)">
          <rect x="50" y="60" width="40" height="20" fill="navy"/>
        </svg>)svg",
        anchorPath, kSize200);
    const RendererBitmap expected = renderInlineWithResvgEnv(
        R"svg(
        <svg xmlns="http://www.w3.org/2000/svg" width="200" height="200" viewBox="0 0 200 200">
          <g transform="translate(100, 100) rotate(90) translate(-100, -100)">
            <rect x="0" y="0" width="80" height="40" fill="navy"/>
          </g>
        </svg>)svg",
        anchorPath, kSize200);
    editor::tests::CompareBitmapToBitmap(actual, expected, "root_svg_transform_origin_with_viewbox",
                                         editor::tests::PixelmatchIdentityParams());
  }

  // 3. Nested `<svg>` with `transform`, `viewBox`, and default `overflow: hidden` clip:
  // transform applies outside the nested `<svg>`'s viewport clip and viewBox mapping, matching
  // an equivalent wrapper `<g transform="...">`.
  for (const char* transform : {"translate(30, 10) scale(0.5)", "translate(100, 20) rotate(30)"}) {
    SCOPED_TRACE(transform);
    const std::string actualSvg = std::string(R"svg(
        <svg xmlns="http://www.w3.org/2000/svg" width="200" height="200" viewBox="0 0 200 200">
          <rect width="200" height="200" fill="white"/>
          <svg x="20" y="20" width="100" height="80" viewBox="0 0 50 40" transform=")svg") +
                                  transform + R"svg(">
            <rect x="-20" y="-20" width="90" height="80" fill="green"/>
            <circle cx="25" cy="20" r="15" fill="orange"/>
          </svg>
        </svg>)svg";
    const std::string expectedSvg = std::string(R"svg(
        <svg xmlns="http://www.w3.org/2000/svg" width="200" height="200" viewBox="0 0 200 200">
          <rect width="200" height="200" fill="white"/>
          <g transform=")svg") + transform +
                                    R"svg(">
            <svg x="20" y="20" width="100" height="80" viewBox="0 0 50 40">
              <rect x="-20" y="-20" width="90" height="80" fill="green"/>
              <circle cx="25" cy="20" r="15" fill="orange"/>
            </svg>
          </g>
        </svg>)svg";
    editor::tests::CompareBitmapToBitmap(
        renderInlineWithResvgEnv(actualSvg, anchorPath, kSize200),
        renderInlineWithResvgEnv(expectedSvg, anchorPath, kSize200),
        "nested_svg_with_transform_and_clip", editor::tests::PixelmatchIdentityParams());
  }

  // 4. Nested `<svg>` without `viewBox`, with `x`/`y`/`width`/`height`, `transform`, and default
  // `overflow: hidden` clip, plus root `<svg>` with explicit `overflow="hidden"` + `transform`.
  {
    const RendererBitmap actual = renderInlineWithResvgEnv(
        R"svg(
        <svg xmlns="http://www.w3.org/2000/svg" width="200" height="200" viewBox="0 0 100 100"
             transform="translate(20, 10)" overflow="hidden">
          <rect x="-10" y="-10" width="120" height="120" fill="#eee"/>
          <svg x="10" y="10" width="50" height="40" transform="translate(15, 5) scale(0.5)">
            <rect x="-20" y="-20" width="100" height="100" fill="teal"/>
          </svg>
        </svg>)svg",
        anchorPath, kSize200);
    const RendererBitmap expected = renderInlineWithResvgEnv(
        R"svg(
        <svg xmlns="http://www.w3.org/2000/svg" width="200" height="200" viewBox="0 0 200 200">
          <g transform="translate(20, 10)">
            <svg x="0" y="0" width="200" height="200" viewBox="0 0 100 100" overflow="hidden">
              <rect x="-10" y="-10" width="120" height="120" fill="#eee"/>
              <g transform="translate(15, 5) scale(0.5)">
                <svg x="10" y="10" width="50" height="40">
                  <rect x="-20" y="-20" width="100" height="100" fill="teal"/>
                </svg>
              </g>
            </svg>
          </g>
        </svg>)svg",
        anchorPath, kSize200);
    editor::tests::CompareBitmapToBitmap(actual, expected,
                                         "root_and_nested_svg_transform_overflow_clip",
                                         editor::tests::PixelmatchIdentityParams());
  }
}

}  // namespace
}  // namespace donner::svg
