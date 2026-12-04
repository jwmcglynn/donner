/// @file
/// Golden-image tests for the renderer API used by Layers panel thumbnails.

#include <gtest/gtest.h>

#include <array>
#include <fstream>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>

#include "donner/base/tests/Runfiles.h"
#include "donner/editor/tests/BitmapGoldenCompare.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/SVGElement.h"
#include "donner/svg/parser/SVGParser.h"
#include "donner/svg/renderer/Renderer.h"

namespace donner::editor::tests {
namespace {

constexpr Vector2i kLayerThumbnailMaxSize(42, 24);

struct LayerGoldenCase {
  std::string_view selector;
  std::string_view label;
  std::string_view goldenPath;
};

constexpr std::array<LayerGoldenCase, 10> kDonnerSplashLayerCases = {{
    {"svg", "document",
     "donner/editor/tests/testdata/layer_thumbnails/donner_splash_root_group.png"},
    {"#Background", "Background",
     "donner/editor/tests/testdata/layer_thumbnails/donner_splash_background.png"},
    {"#Sunburst", "Sunburst",
     "donner/editor/tests/testdata/layer_thumbnails/donner_splash_sunburst.png"},
    {"#Background_sticker", "Background_sticker",
     "donner/editor/tests/testdata/layer_thumbnails/donner_splash_background_sticker.png"},
    {"#Blue_center_burst", "Blue_center_burst",
     "donner/editor/tests/testdata/layer_thumbnails/donner_splash_blue_center_burst.png"},
    {"#Lightning_logo_hit_bursts", "Lightning_logo_hit_bursts",
     "donner/editor/tests/testdata/layer_thumbnails/donner_splash_lightning_logo_hit_bursts.png"},
    {"#Donner", "Donner", "donner/editor/tests/testdata/layer_thumbnails/donner_splash_donner.png"},
    {"#Donner_line", "Donner_line",
     "donner/editor/tests/testdata/layer_thumbnails/donner_splash_donner_line.png"},
    {"#Lightning_glow_dark", "Lightning_glow_dark",
     "donner/editor/tests/testdata/layer_thumbnails/donner_splash_lightning_glow_dark.png"},
    {"#Lightning_glow_bright", "Lightning_glow_bright",
     "donner/editor/tests/testdata/layer_thumbnails/donner_splash_lightning_glow_bright.png"},
}};

std::string ReadFixture(std::string_view path) {
  std::ifstream input{donner::Runfiles::instance().Rlocation(std::string(path))};
  std::ostringstream buffer;
  buffer << input.rdbuf();
  return buffer.str();
}

svg::SVGDocument ParseDonnerSplash() {
  const std::string source = ReadFixture("donner_splash.svg");
  EXPECT_FALSE(source.empty());

  ParseWarningSink warningSink = ParseWarningSink::Disabled();
  auto parsed = svg::parser::SVGParser::ParseSVG(source, warningSink);
  EXPECT_FALSE(parsed.hasError()) << parsed.error();
  return std::move(parsed.result());
}

std::string GoldenPathForBackend(std::string_view path, bool usesTexturePresentation) {
  std::string result(path);
  if (usesTexturePresentation) {
    result.insert(result.rfind('.'), "_geode");
  }
  return result;
}

}  // namespace

TEST(LayerThumbnailGoldenTest, DonnerSplashLayerThumbnailsMatchGoldens) {
  svg::SVGDocument document = ParseDonnerSplash();
  svg::Renderer renderer;

  // TinySkia rasterizes these thumbnails identically everywhere, so that arm stays bit-exact.
  // The Geode goldens are one GPU's rasterization and no other GPU reproduces them bit-exactly:
  // measured against the committed goldens on Apple Metal, up to a quarter of each 42x24
  // thumbnail differs, every difference at most three LSB apart except two pixels whose alpha is
  // 2-3 (where unpremultiplying amplifies a one-LSB coverage difference into a large RGB delta).
  // The Geode arm therefore compares at the renderer suite's perceptual threshold with
  // antialiased pixels excluded, still allowing no pixel to exceed it. A bit-exact GPU golden is
  // not portable across rasterizers and cannot gate CI.
  // Pixelmatch 2.0 OKLab tips one documented ≤3-LSB pixel over the 0.02 threshold where 1.x YIQ
  // held it under (measured: 35 sub-threshold pixels, 1 counted). The 2px allowance covers that
  // single comparator-metric pixel with one spare for GPU rounding (PR #1285).
  const BitmapGoldenCompareParams compareParams =
      renderer.requiresTextureSnapshotPresentation()
          ? ApprovedPixelToleranceParams(0.02f, 2, /*includeAntiAliasing=*/false)
          : PixelmatchIdentityParams();

  for (const LayerGoldenCase& testCase : kDonnerSplashLayerCases) {
    std::optional<svg::SVGElement> element =
        testCase.selector == "svg" ? std::optional<svg::SVGElement>(document.svgElement())
                                   : document.querySelector(testCase.selector);
    ASSERT_TRUE(element.has_value()) << "Missing layer selector " << testCase.selector;

    const svg::RendererBitmap bitmap =
        renderer.renderElement(*element, kLayerThumbnailMaxSize).bitmap();
    ASSERT_FALSE(bitmap.empty()) << "Layer " << testCase.label << " produced an empty thumbnail";

    const std::string goldenPath =
        GoldenPathForBackend(testCase.goldenPath, renderer.requiresTextureSnapshotPresentation());
    CompareBitmapToGolden(bitmap, goldenPath, testCase.label, compareParams);
  }
}

}  // namespace donner::editor::tests
