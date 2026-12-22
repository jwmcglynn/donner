#include "donner/editor/SamplePickerPresenter.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdlib>
#include <filesystem>
#include <limits>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "donner/editor/EditorSampleCatalog.h"
#include "donner/editor/EditorTheme.h"
#include "donner/editor/ImGuiIncludes.h"
#include "donner/editor/gui/EditorWindow.h"
#include "donner/editor/tests/TestEditorWindow.h"
#include "donner/svg/renderer/RendererImageIO.h"

namespace donner::editor {
namespace {

using tests::TestEditorWindow;

TEST(SamplePickerPresenter, NarrowLayoutUsesOneTouchSizedColumn) {
  const SamplePickerLayout layout = ComputeSamplePickerLayout(480.0f, 4u);

  EXPECT_EQ(layout.mode, SamplePickerLayoutMode::Narrow);
  EXPECT_EQ(layout.columns, 1u);
  EXPECT_EQ(layout.rows, 4u);
  EXPECT_GE(layout.cardWidth, 0.0f);
  EXPECT_GE(layout.cardHeight, kSamplePickerMinTouchTarget);
  EXPECT_FLOAT_EQ(layout.cardHeight, 96.0f);
}

TEST(SamplePickerPresenter, WideLayoutUsesCompactBoundedColumns) {
  const SamplePickerLayout layout = ComputeSamplePickerLayout(1024.0f, 4u);

  EXPECT_EQ(layout.mode, SamplePickerLayoutMode::Wide);
  EXPECT_EQ(layout.columns, 3u);
  EXPECT_EQ(layout.rows, 2u);
  EXPECT_GT(layout.cardWidth, 0.0f);
  EXPECT_GE(layout.cardHeight, kSamplePickerMinTouchTarget);
  EXPECT_FLOAT_EQ(layout.cardHeight, 96.0f);
  EXPECT_FLOAT_EQ(layout.cardWidth * 3.0f + 12.0f * 2.0f, 1024.0f);
}

TEST(SamplePickerPresenter, LayoutClampsInvalidWidthAndVisibleCount) {
  const SamplePickerLayout layout =
      ComputeSamplePickerLayout(-20.0f, kSamplePickerMaxVisibleSamples + 4u);

  EXPECT_EQ(layout.mode, SamplePickerLayoutMode::Narrow);
  EXPECT_EQ(layout.columns, 1u);
  EXPECT_EQ(layout.rows, kSamplePickerMaxVisibleSamples);
  EXPECT_FLOAT_EQ(layout.cardWidth, 0.0f);

  // Non-finite widths clamp to zero as well.
  const SamplePickerLayout infiniteLayout =
      ComputeSamplePickerLayout(std::numeric_limits<float>::infinity(), 4u);
  EXPECT_EQ(infiniteLayout.mode, SamplePickerLayoutMode::Narrow);
  EXPECT_EQ(infiniteLayout.columns, 1u);
  EXPECT_FLOAT_EQ(infiniteLayout.cardWidth, 0.0f);
}

TEST(SamplePickerPresenter, EmptyCatalogLayoutHasNoRowsOrColumns) {
  const SamplePickerLayout layout = ComputeSamplePickerLayout(800.0f, 0u);

  EXPECT_EQ(layout.columns, 0u);
  EXPECT_EQ(layout.rows, 0u);
  EXPECT_FLOAT_EQ(layout.cardWidth, 0.0f);
}

TEST(SamplePickerPresenter, DescriptionsCoverCatalogAndFallback) {
  constexpr std::array<std::string_view, 4> kSampleIds = {"donner-splash", "basic-shapes",
                                                          "text-style", "gradients-clip"};
  for (const std::string_view id : kSampleIds) {
    EXPECT_FALSE(SamplePickerDescription(id).empty());
  }
  EXPECT_EQ(SamplePickerDescription("animation"), "Hover, press, and click to animate");
  EXPECT_EQ(SamplePickerDescription("unknown"), "Built-in SVG sample");
}

TEST(SamplePickerPresenter, CommandsProduceSemanticActions) {
  SamplePickerActions actions;

  ApplySamplePickerCommand(true, SamplePickerCommand::Dismiss, {}, &actions);
  EXPECT_TRUE(actions.dismiss);

  actions = SamplePickerActions{};
  ApplySamplePickerCommand(true, SamplePickerCommand::OpenFile, {}, &actions);
  EXPECT_TRUE(actions.openFile);

  actions = SamplePickerActions{};
  ApplySamplePickerCommand(true, SamplePickerCommand::NewDocument, {}, &actions);
  EXPECT_TRUE(actions.newDocument);
  EXPECT_FALSE(actions.openFile);

  actions = SamplePickerActions{};

  ApplySamplePickerCommand(false, SamplePickerCommand::LoadSample, "basic-shapes", &actions);
  EXPECT_FALSE(actions.loadSample);
  EXPECT_TRUE(actions.sampleId.empty());

  ApplySamplePickerCommand(true, SamplePickerCommand::LoadSample, "basic-shapes", &actions);
  EXPECT_TRUE(actions.loadSample);
  EXPECT_EQ(actions.sampleId, "basic-shapes");
  EXPECT_FALSE(actions.openGitHub);

  actions = SamplePickerActions{};
  ApplySamplePickerCommand(true, SamplePickerCommand::OpenGitHub, {}, &actions);
  EXPECT_FALSE(actions.loadSample);
  EXPECT_TRUE(actions.openGitHub);
}

TEST(SamplePickerPresenter, CommandsIgnoreEmptySampleAndNullAccumulator) {
  SamplePickerActions actions;
  ApplySamplePickerCommand(true, SamplePickerCommand::LoadSample, {}, &actions);
  EXPECT_FALSE(actions.loadSample);
  EXPECT_TRUE(actions.sampleId.empty());

  ApplySamplePickerCommand(true, SamplePickerCommand::LoadSample, "unknown", &actions);
  EXPECT_FALSE(actions.loadSample);
  EXPECT_TRUE(actions.sampleId.empty());

  ApplySamplePickerCommand(true, SamplePickerCommand::OpenGitHub, {}, nullptr);
  EXPECT_FALSE(actions.openGitHub);
}

// ---------------------------------------------------------------------------
// Rendered picker behavior (headless ImGui)
// ---------------------------------------------------------------------------

/// True when no action flag is set on @p actions.
bool NoActions(const SamplePickerActions& actions) {
  return !actions.dismiss && !actions.openFile && !actions.newDocument && !actions.loadSample &&
         !actions.openGitHub && actions.sampleId.empty();
}

/// Accumulate every edge-triggered flag from @p frame into @p merged.
void MergeActions(SamplePickerActions& merged, const SamplePickerActions& frame) {
  merged.dismiss = merged.dismiss || frame.dismiss;
  merged.openFile = merged.openFile || frame.openFile;
  merged.newDocument = merged.newDocument || frame.newDocument;
  merged.loadSample = merged.loadSample || frame.loadSample;
  merged.openGitHub = merged.openGitHub || frame.openGitHub;
  if (!frame.sampleId.empty()) {
    merged.sampleId = frame.sampleId;
  }
}

class SamplePickerPresenterImGuiTest : public ::testing::Test {
protected:
  void SetUp() override {
    IMGUI_CHECKVERSION();
    context_ = ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.DisplaySize = ImVec2(1200.0f, 800.0f);
    io.DeltaTime = 1.0f / 60.0f;
    io.ConfigMacOSXBehaviors = false;
    io.Fonts->Build();
  }

  void TearDown() override {
    ImGui::DestroyContext(context_);
    context_ = nullptr;
  }

  /// Render one picker frame in a host window of the given width.
  SamplePickerActions Frame(const SamplePickerState& state,
                            const SamplePickerThumbnailProvider& provider, float hostWidth,
                            const ImVec2& mouse = ImVec2(-100.0f, -100.0f), bool mouseDown = false,
                            float hostHeight = 760.0f) {
    ImGuiIO& io = ImGui::GetIO();
    io.DisplaySize = ImVec2(1200.0f, 800.0f);
    io.AddMousePosEvent(mouse.x, mouse.y);
    io.AddMouseButtonEvent(0, mouseDown);
    ImGui::NewFrame();
    ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f), ImGuiCond_Always);
    ImGui::SetNextWindowSize(ImVec2(hostWidth, hostHeight), ImGuiCond_Always);
    ImGui::Begin("##sample_picker_host", nullptr,
                 ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove |
                     ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoScrollbar);
    ImGui::SetWindowFontScale(fontScale_);
    const SamplePickerActions actions = presenter_.render(state, provider);
    ImGui::End();
    ImGui::Render();
    const ImDrawData* drawData = ImGui::GetDrawData();
    lastVertexCount_ = drawData != nullptr ? drawData->TotalVtxCount : 0;
    return actions;
  }

  /// Simulate a full left-button click (press frame + release frame) at
  /// @p mouse and return the merged actions of both frames.
  SamplePickerActions Click(const SamplePickerState& state,
                            const SamplePickerThumbnailProvider& provider, float hostWidth,
                            const ImVec2& mouse) {
    SamplePickerActions merged = Frame(state, provider, hostWidth, mouse, /*mouseDown=*/true);
    MergeActions(merged, Frame(state, provider, hostWidth, mouse, /*mouseDown=*/false));
    return merged;
  }

  SamplePickerPresenter presenter_;
  int lastVertexCount_ = 0;
  float fontScale_ = 1.0f;

private:
  ImGuiContext* context_ = nullptr;
};

TEST(SamplePickerPresenterCapture, CapturesNarrowAndWideGallery) {
  const char* outputDirectory = std::getenv("TEST_UNDECLARED_OUTPUTS_DIR");
  ASSERT_NE(outputDirectory, nullptr);
  for (const int width : {360, 720, 1024}) {
    SCOPED_TRACE(width);
    gui::EditorWindowOptions options;
    options.initialWidth = width;
    options.initialHeight = 900;
    options.visible = false;
    options.offscreen = true;
    options.forceOffscreenRenderTarget = true;
    options.enableFramebufferReadback = true;
    options.offscreenContentScale = 1.0;
    TestEditorWindow window(options);
    ASSERT_TRUE(window.valid()) << "Gallery capture requires the real offscreen UI backend";
    svg::RendererBitmap bitmap;
    for (int frame = 0; frame < 2; ++frame) {
      window.beginFrame();
      ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f), ImGuiCond_Always);
      ImGui::SetNextWindowSize(ImVec2(static_cast<float>(width), 900.0f), ImGuiCond_Always);
      ImGui::Begin("Gallery", nullptr,
                   ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
                       ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings);
      (void)SamplePickerPresenter{}.render(SamplePickerState{});
      ImGui::End();
      bitmap = window.endFrameAndReadPixels();
    }
    ASSERT_FALSE(bitmap.empty());
    ASSERT_THAT(bitmap.dimensions, testing::Eq(Vector2i(width, 900)));
    const auto path =
        std::filesystem::path(outputDirectory) / ("gallery-" + std::to_string(width) + ".png");
    EXPECT_TRUE(svg::RendererImageIO::writeRgbaPixelsToPngFile(
        path.string().c_str(), bitmap.pixels, bitmap.dimensions.x, bitmap.dimensions.y,
        bitmap.rowBytes / 4u));
  }
}

TEST_F(SamplePickerPresenterImGuiTest, HiddenPickerEmitsNothingAndSkipsDrawing) {
  SamplePickerState hidden;
  hidden.visible = false;

  EXPECT_TRUE(NoActions(Frame(hidden, {}, 1024.0f)));
  const int hiddenVertexCount = lastVertexCount_;

  EXPECT_TRUE(NoActions(Frame(SamplePickerState{}, {}, 1024.0f)));
  EXPECT_GT(lastVertexCount_, hiddenVertexCount);
}

TEST_F(SamplePickerPresenterImGuiTest,
       RequestsEveryVisibleThumbnailAndDoesNotDrawSyntheticDocumentArt) {
  const std::span<const EditorSample> samples = GetEditorSampleCatalog();
  ASSERT_FALSE(samples.empty());

  SamplePickerState state;
  state.selectedSampleId = samples.front().id;  // Exercises the selected-card styling.

  std::vector<std::pair<std::string, std::size_t>> requests;
  const SamplePickerThumbnailProvider provider = [&requests](const EditorSample& sample,
                                                             std::size_t index) {
    requests.emplace_back(std::string(sample.id), index);
    SamplePickerThumbnail thumbnail;
    // Alternate landscape/portrait art so both letterbox arms are drawn.
    thumbnail.texture = static_cast<ImTextureID>(0x1234);
    thumbnail.aspectRatio = index % 2 == 0 ? 1.8f : 0.5f;
    return thumbnail;
  };

  // A wide pane lays the catalog out in a multi-column grid; rendering asks
  // the provider for exactly one thumbnail per visible sample, in order.
  EXPECT_TRUE(NoActions(Frame(state, provider, 1024.0f)));
  const std::size_t visibleCount = std::min(samples.size(), kSamplePickerMaxVisibleSamples);
  ASSERT_EQ(requests.size(), visibleCount);
  for (std::size_t i = 0; i < visibleCount; ++i) {
    EXPECT_EQ(requests[i].first, std::string_view(samples[i].id));
    EXPECT_EQ(requests[i].second, i);
  }

  // Without a provider the cards still emit no actions. The thumbnail wells must remain neutral
  // while asynchronous SVG raster work is pending. Missing
  // textures must not be replaced with synthetic document art: removing one textured quad per
  // visible card is the only draw-geometry difference.
  const int thumbnailVertexCount = lastVertexCount_;
  EXPECT_TRUE(NoActions(Frame(state, {}, 1024.0f)));
  constexpr int kVerticesPerImageQuad = 4;
  EXPECT_EQ(lastVertexCount_ + static_cast<int>(visibleCount) * kVerticesPerImageQuad,
            thumbnailVertexCount);
}

TEST_F(SamplePickerPresenterImGuiTest, EveryCardRetainsAllTitleAndDescriptionGlyphs) {
  for (const auto [hostWidth, fontScale] : {std::pair{360.0f, 1.0f}, std::pair{720.0f, 1.0f},
                                            std::pair{1024.0f, 1.0f}, std::pair{720.0f, 2.0f}}) {
    SCOPED_TRACE(hostWidth);
    SCOPED_TRACE(fontScale);
    fontScale_ = fontScale;
    std::vector<int> cardVertexStarts;
    ImDrawList* drawList = nullptr;
    const SamplePickerThumbnailProvider provider = [&](const EditorSample&, std::size_t) {
      drawList = ImGui::GetWindowDrawList();
      cardVertexStarts.push_back(drawList->VtxBuffer.Size);
      return SamplePickerThumbnail{};
    };
    Frame(SamplePickerState{}, provider, hostWidth);
    cardVertexStarts.clear();
    Frame(SamplePickerState{}, provider, hostWidth);
    ASSERT_NE(drawList, nullptr);
    cardVertexStarts.push_back(drawList->VtxBuffer.Size);
    const auto samples = GetEditorSampleCatalog();
    ASSERT_EQ(cardVertexStarts.size(), samples.size() + 1u);
    const EditorTheme& theme = EditorTheme::Active();
    for (std::size_t index = 0; index < samples.size(); ++index) {
      SCOPED_TRACE(samples[index].id);
      int expectedGlyphs = 0;
      for (const std::string_view text :
           {samples[index].title, SamplePickerDescription(samples[index].id)}) {
        for (const unsigned char character : text) {
          const ImFontGlyph* glyph = ImGui::GetFont()->FindGlyph(character);
          expectedGlyphs += glyph != nullptr && glyph->Visible ? 1 : 0;
        }
      }
      int textVertices = 0;
      for (int vertex = cardVertexStarts[index]; vertex < cardVertexStarts[index + 1u]; ++vertex) {
        const ImU32 color = drawList->VtxBuffer[vertex].col;
        textVertices += color == theme.textPrimary || color == theme.textMuted ? 1 : 0;
      }
      EXPECT_EQ(textVertices, expectedGlyphs * 4)
          << "Every title and description glyph must survive the card clip rectangle";
    }
  }
}

TEST_F(SamplePickerPresenterImGuiTest, ReportsOnlyCardsIntersectingTheCurrentClipRegion) {
  SamplePickerState state;
  Frame(state, {}, 480.0f, ImVec2(-100.0f, -100.0f), false, 320.0f);
  const auto clipped = Frame(state, {}, 480.0f, ImVec2(-100.0f, -100.0f), false, 320.0f);
  ASSERT_FALSE(clipped.visibleSampleIndices.empty());
  EXPECT_LT(clipped.visibleSampleIndices.size(), GetEditorSampleCatalog().size());
  EXPECT_EQ(clipped.visibleSampleIndices.front(), 0u);
  state.visible = false;
  EXPECT_TRUE(Frame(state, {}, 480.0f).visibleSampleIndices.empty());
}

TEST_F(SamplePickerPresenterImGuiTest, ClickingDismissButtonEmitsDismiss) {
  const SamplePickerState state;
  constexpr float kHostWidth = 1024.0f;

  Frame(state, {}, kHostWidth);  // Warm-up frame for hover state.

  // The dismiss button is a 44px square hugging the top-right content edge;
  // probe leftward along its row.
  SamplePickerActions dismissed;
  for (float x = 1014.0f; x >= 900.0f; x -= 6.0f) {
    const SamplePickerActions actions = Click(state, {}, kHostWidth, ImVec2(x, 30.0f));
    EXPECT_FALSE(actions.openFile);
    EXPECT_FALSE(actions.loadSample);
    EXPECT_FALSE(actions.openGitHub);
    if (actions.dismiss) {
      dismissed = actions;
      break;
    }
  }

  EXPECT_TRUE(dismissed.dismiss) << "Dismiss button not found along the top-right edge";
}

TEST_F(SamplePickerPresenterImGuiTest, ClickingActionButtonsEmitsNewDocumentOpenFileAndOpenGitHub) {
  const SamplePickerState state;
  constexpr float kHostWidth = 1024.0f;

  Frame(state, {}, kHostWidth);

  // Scan the action-button band for the three primary actions. The "New SVG"
  // and "Open SVG" buttons are 44px touch targets while the GitHub hyperlink
  // is a thin centered text link, so probe a grid across the whole band.
  bool foundNew = false;
  bool foundOpen = false;
  bool foundGit = false;
  for (float y = 40.0f; y <= 200.0f && !(foundNew && foundOpen && foundGit); y += 4.0f) {
    for (float x = 0.0f; x <= 800.0f && !(foundNew && foundOpen && foundGit); x += 8.0f) {
      const SamplePickerActions actions = Click(state, {}, kHostWidth, ImVec2(x, y));
      EXPECT_FALSE(actions.dismiss);
      EXPECT_FALSE(actions.loadSample);
      foundNew = foundNew || actions.newDocument;
      foundOpen = foundOpen || actions.openFile;
      foundGit = foundGit || actions.openGitHub;
    }
  }
  EXPECT_TRUE(foundNew) << "New SVG button not found";
  EXPECT_TRUE(foundOpen) << "Open SVG button not found";
  EXPECT_TRUE(foundGit) << "GitHub hyperlink not found on the action band";
}

TEST_F(SamplePickerPresenterImGuiTest, ClickingFirstSampleCardLoadsThatSample) {
  const std::span<const EditorSample> samples = GetEditorSampleCatalog();
  ASSERT_FALSE(samples.empty());

  SamplePickerState state;
  if (samples.size() > 1u) {
    state.selectedSampleId = samples[1].id;  // Selected styling on an unclicked card.
  }

  // A narrow pane stacks full-width cards in one column, so the first card
  // encountered scanning down the pane center is the first catalog entry.
  constexpr float kHostWidth = 500.0f;
  Frame(state, {}, kHostWidth);

  SamplePickerActions loaded;
  for (float y = 56.0f; y <= 740.0f; y += 8.0f) {
    const SamplePickerActions actions = Click(state, {}, kHostWidth, ImVec2(250.0f, y));
    EXPECT_FALSE(actions.dismiss);
    if (actions.loadSample) {
      loaded = actions;
      break;
    }
  }

  ASSERT_TRUE(loaded.loadSample) << "No sample card found scanning down the narrow pane";
  EXPECT_EQ(loaded.sampleId, std::string_view(samples.front().id));
}

}  // namespace
}  // namespace donner::editor
