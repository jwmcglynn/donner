/// @file
/// Bit-exact TinySkia golden regression for LayersPanel::refreshSnapshot() thumbnails.

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <array>
#include <fstream>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>

#include "donner/base/tests/Runfiles.h"
#include "donner/editor/EditorApp.h"
#include "donner/editor/LayersPanel.h"
#include "donner/editor/tests/BitmapGoldenCompare.h"
#include "donner/svg/renderer/RendererInterface.h"

namespace donner::editor {
namespace {

struct LayerThumbnailGoldenCase {
  std::string_view displayName;
  std::string_view goldenPath;
};

constexpr std::array<LayerThumbnailGoldenCase, 9> kDonnerSplashLayerThumbnailGoldenCases = {{
    {"Background", "donner/editor/tests/testdata/layer_thumbnails/donner_splash_background.png"},
    {"Sunburst", "donner/editor/tests/testdata/layer_thumbnails/donner_splash_sunburst.png"},
    {"Background_sticker",
     "donner/editor/tests/testdata/layer_thumbnails/donner_splash_background_sticker.png"},
    {"Blue_center_burst",
     "donner/editor/tests/testdata/layer_thumbnails/donner_splash_blue_center_burst.png"},
    {"Lightning_logo_hit_bursts",
     "donner/editor/tests/testdata/layer_thumbnails/"
     "donner_splash_lightning_logo_hit_bursts.png"},
    {"Donner", "donner/editor/tests/testdata/layer_thumbnails/donner_splash_donner.png"},
    {"Donner_line", "donner/editor/tests/testdata/layer_thumbnails/donner_splash_donner_line.png"},
    {"Lightning_glow_dark",
     "donner/editor/tests/testdata/layer_thumbnails/donner_splash_lightning_glow_dark.png"},
    {"Lightning_glow_bright",
     "donner/editor/tests/testdata/layer_thumbnails/donner_splash_lightning_glow_bright.png"},
}};

std::string ReadFixture(std::string_view path) {
  std::ifstream input{donner::Runfiles::instance().Rlocation(std::string(path))};
  std::ostringstream buffer;
  buffer << input.rdbuf();
  return buffer.str();
}

std::optional<LayerTreeRow> FindRow(const LayersPanel& panel, std::string_view name) {
  for (const LayerTreeRow& row : panel.rows()) {
    if (row.displayName == name) {
      return row;
    }
  }
  return std::nullopt;
}

TEST(LayersPanelTest, DonnerSplashRowThumbnailsMatchApprovedRendererGoldens) {
  EditorApp app;
  const std::string source = ReadFixture("donner_splash.svg");
  ASSERT_FALSE(source.empty());
  ASSERT_TRUE(app.loadFromString(source));

  LayersPanel panel;
  panel.refreshSnapshot(app);

  ASSERT_THAT(panel.rows(), testing::SizeIs(153));
  for (const LayerTreeRow& row : panel.rows()) {
    EXPECT_THAT(panel.rowThumbnail(row.stableId), testing::NotNull())
        << "Missing splash thumbnail for " << row.displayName;
  }

  for (const LayerThumbnailGoldenCase& testCase : kDonnerSplashLayerThumbnailGoldenCases) {
    const std::optional<LayerTreeRow> row = FindRow(panel, testCase.displayName);
    ASSERT_TRUE(row.has_value()) << "Missing layer row " << testCase.displayName;

    const svg::RendererImage* thumbnail = panel.rowThumbnail(row->stableId);
    ASSERT_NE(thumbnail, nullptr) << "Layer " << testCase.displayName
                                  << " must have a rendered thumbnail";
    CompareBitmapToGolden(thumbnail->bitmap(), testCase.goldenPath, testCase.displayName,
                          tests::PixelmatchIdentityParams());
  }
}

}  // namespace
}  // namespace donner::editor
