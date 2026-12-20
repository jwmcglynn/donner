#include "donner/editor/EditorSampleCatalog.h"

#include <array>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>

#include "donner/base/Box.h"
#include "donner/base/ParseWarningSink.h"
#include "donner/svg/SVGSVGElement.h"
#include "donner/svg/parser/SVGParser.h"
#include "donner/svg/renderer/Renderer.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"

namespace donner::editor {
namespace {

using ::testing::MatchesRegex;

TEST(EditorSampleCatalog, HasStableUniqueAsciiIdsInDisplayOrder) {
  const std::span<const EditorSample> samples = GetEditorSampleCatalog();
  ASSERT_EQ(samples.size(), 6u);

  constexpr std::array<std::string_view, 6> kExpectedIds = {
      "donner-splash", "geode-splash", "basic-shapes", "text-style", "gradients-clip", "animation"};
  std::unordered_set<std::string_view> ids;
  for (std::size_t i = 0; i < samples.size(); ++i) {
    EXPECT_EQ(samples[i].id, kExpectedIds[i]);
    EXPECT_TRUE(ids.insert(samples[i].id).second);
    // Stable IDs are ASCII letters, digits and '-' only.
    EXPECT_THAT(std::string(samples[i].id), MatchesRegex("[A-Za-z0-9-]+"));
  }
}

TEST(EditorSampleCatalog, PreviewWorkClassKeepsFilteredSplashesOutOfTheFirstGpuSlot) {
  for (const EditorSample& sample : GetEditorSampleCatalog()) {
    const bool filteredSplash = sample.id == "donner-splash" || sample.id == "geode-splash";
    EXPECT_THAT(sample.previewWork,
                testing::Eq(filteredSplash ? EditorSamplePreviewWork::FilterHeavy
                                           : EditorSamplePreviewWork::Ordinary))
        << sample.id;
  }
}

TEST(EditorSampleCatalog, EntriesHaveTitlesAndSources) {
  for (const EditorSample& sample : GetEditorSampleCatalog()) {
    EXPECT_FALSE(sample.id.empty());
    EXPECT_FALSE(sample.title.empty()) << sample.id;
    EXPECT_FALSE(sample.source.empty()) << sample.id;
    EXPECT_EQ(FindEditorSample(sample.id), &sample);
  }
  EXPECT_EQ(FindEditorSample("missing-sample"), nullptr);
}

TEST(EditorSampleCatalog, ShowcaseSampleRemovedFromCatalog) {
  const EditorSample* showcase = FindEditorSample("donner-showcase");
  EXPECT_EQ(showcase, nullptr);
}

TEST(EditorSampleCatalog, SourcesParseWithUsableRootDimensions) {
  for (const EditorSample& sample : GetEditorSampleCatalog()) {
    ParseWarningSink warningSink = ParseWarningSink::Disabled();
    auto result = svg::parser::SVGParser::ParseSVG(sample.source, warningSink);
    ASSERT_FALSE(result.hasError()) << sample.id << ": " << result.error();

    svg::SVGDocument document = std::move(result).result();
    const svg::SVGSVGElement root = document.svgElement();
    const std::optional<Box2d> viewBox = root.viewBox();
    ASSERT_TRUE(viewBox.has_value()) << sample.id << " has no viewBox";
    EXPECT_GT(viewBox->width(), 0.0) << sample.id;
    EXPECT_GT(viewBox->height(), 0.0) << sample.id;

    ASSERT_TRUE(root.width().has_value()) << sample.id << " has no width";
    ASSERT_TRUE(root.height().has_value()) << sample.id << " has no height";
    EXPECT_GT(root.width()->value, 0.0) << sample.id;
    EXPECT_GT(root.height()->value, 0.0) << sample.id;
  }
}

TEST(EditorSampleCatalog, SourcesRenderNonemptyPickerThumbnails) {
  svg::Renderer renderer;
  for (const EditorSample& sample : GetEditorSampleCatalog()) {
    ParseWarningSink warningSink = ParseWarningSink::Disabled();
    auto result = svg::parser::SVGParser::ParseSVG(sample.source, warningSink);
    ASSERT_FALSE(result.hasError()) << sample.id << ": " << result.error();

    svg::SVGDocument document = std::move(result).result();
    document.setCanvasSize(192, 120);
    renderer.draw(document);
    const svg::RendererBitmap bitmap = renderer.takeSnapshot();
    EXPECT_FALSE(bitmap.empty()) << sample.id;
    EXPECT_GT(bitmap.dimensions.x, 0) << sample.id;
    EXPECT_GT(bitmap.dimensions.y, 0) << sample.id;
    EXPECT_LE(bitmap.dimensions.x, 192) << sample.id;
    EXPECT_LE(bitmap.dimensions.y, 120) << sample.id;
  }
}

}  // namespace
}  // namespace donner::editor
