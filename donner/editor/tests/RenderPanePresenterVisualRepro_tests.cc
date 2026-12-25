#include <gmock/gmock.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <optional>
#include <ostream>
#include <string>
#include <string_view>
#include <utility>

#include "donner/base/MathUtils.h"
#include "donner/base/tests/TestTempDir.h"
#include "donner/editor/DocumentPresentationCompositor.h"
#include "donner/editor/DocumentPresenter.h"
#include "donner/editor/EditorApp.h"
#include "donner/editor/EditorShellPresentation.h"
#include "donner/editor/ImGuiIncludes.h"
#include "donner/editor/MenuBarPresenter.h"
#include "donner/editor/RenderCoordinator.h"
#include "donner/editor/RenderPanePresenter.h"
#include "donner/editor/gui/EditorWindow.h"
#include "donner/editor/tests/BitmapGoldenCompare.h"
#include "donner/editor/tests/FramePresentationTestAccess.h"
#include "donner/svg/renderer/RendererImageIO.h"
#include "donner/svg/renderer/tests/RgbaTestMatchers.h"
#include "gtest/gtest.h"

namespace donner::editor {
namespace {

using svg::test::Rgba;
using ::testing::Eq;
using ::testing::Lt;

constexpr int kLogicalWidth = 320;
constexpr int kLogicalHeight = 220;
constexpr Entity kHiddenLayerEntity = static_cast<Entity>(42);
constexpr Entity kVisibleDragEntity = static_cast<Entity>(7);
constexpr std::array<std::uint8_t, 4> kBackground = {236, 239, 242, 255};
constexpr std::array<std::uint8_t, 4> kHiddenStaleLayer = {224, 67, 57, 255};
constexpr std::array<std::uint8_t, 4> kVisibleDragLayer = {33, 150, 243, 255};

std::shared_ptr<geode::GeodeDevice> PresentationDevice(gui::EditorWindow& window) {
#ifdef DONNER_EDITOR_WGPU
  return window.geodeFramebufferDevice();
#else
  return window.geodeDevice();
#endif
}

svg::RendererBitmap MakeBitmap(int width, int height, std::array<std::uint8_t, 4> rgba) {
  svg::RendererBitmap bitmap;
  bitmap.dimensions = Vector2i(width, height);
  bitmap.rowBytes = static_cast<std::size_t>(width) * 4u;
  bitmap.alphaType = svg::AlphaType::Unpremultiplied;
  bitmap.pixels.resize(bitmap.rowBytes * static_cast<std::size_t>(height));
  for (std::size_t offset = 0; offset + 3u < bitmap.pixels.size(); offset += 4u) {
    bitmap.pixels[offset + 0u] = rgba[0];
    bitmap.pixels[offset + 1u] = rgba[1];
    bitmap.pixels[offset + 2u] = rgba[2];
    bitmap.pixels[offset + 3u] = rgba[3];
  }
  return bitmap;
}

RenderResult::CompositedTile MakeTile(std::string id, RenderResult::CompositedTile::Kind kind,
                                      Entity layerEntity, Vector2d offset, Vector2d size,
                                      std::array<std::uint8_t, 4> rgba, bool isDragTarget) {
  RenderResult::CompositedTile tile;
  tile.kind = kind;
  tile.id = std::move(id);
  tile.layerEntity = layerEntity;
  tile.generation = 1;
  tile.bitmap = MakeBitmap(static_cast<int>(size.x), static_cast<int>(size.y), rgba);
  tile.bitmapDimsPx = tile.bitmap.dimensions;
  tile.rasterCanvasSize = Vector2i(kLogicalWidth, kLogicalHeight);
  tile.canvasOffsetDoc = offset;
  tile.bitmapDimsDoc = size;
  tile.isDragTarget = isDragTarget;
  return tile;
}

RenderResult::CompositedPreview MakePreview(bool includeHiddenLayer) {
  RenderResult::CompositedPreview preview;
  preview.entity = kVisibleDragEntity;
  preview.tiles.push_back(MakeTile("seg:0", RenderResult::CompositedTile::Kind::Segment, entt::null,
                                   Vector2d(0.0, 0.0), Vector2d(kLogicalWidth, kLogicalHeight),
                                   kBackground, false));

  if (includeHiddenLayer) {
    preview.tiles.push_back(MakeTile("layer:42", RenderResult::CompositedTile::Kind::Layer,
                                     kHiddenLayerEntity, Vector2d(54.0, 44.0), Vector2d(78.0, 78.0),
                                     kHiddenStaleLayer, false));
  }

  preview.tiles.push_back(MakeTile("layer:7", RenderResult::CompositedTile::Kind::Layer,
                                   kVisibleDragEntity, Vector2d(202.0, 44.0), Vector2d(78.0, 78.0),
                                   kVisibleDragLayer, true));
  return preview;
}

EditorRasterViewport RasterViewportForTest(bool viewportBounded) {
  EditorRasterViewport viewport;
  viewport.documentRect = Box2d::FromXYWH(0.0, 0.0, static_cast<double>(kLogicalWidth),
                                          static_cast<double>(kLogicalHeight));
  viewport.outputSizePx = Vector2i(kLogicalWidth, kLogicalHeight);
  viewport.semanticCanvasSizePx = Vector2i(kLogicalWidth, kLogicalHeight);
  viewport.outputFromDocument = Transform2d();
  viewport.viewportBounded = viewportBounded;
  return viewport;
}

std::filesystem::path StableOutputDir() {
  // A fixed, easy-to-open location for the diagnostic screenshots. Prefer the
  // per-test scratch dir (TestTempDir): a fixed directory name in the shared
  // system temp collides across users on remote-execution workers - a
  // directory created by one worker user is unwritable for the next. The
  // canonical CI artifacts still land in $TEST_UNDECLARED_OUTPUTS_DIR below.
  return TestTempDir() / "donner-display-none-ui-repro";
}

// Write a diagnostic PNG, returning false if the destination could not be
// written. Used best-effort for the developer-convenience temp-dir copy (whose
// shared path may be unwritable under a sandboxed/remote test runner) and as a
// hard requirement for the canonical $TEST_UNDECLARED_OUTPUTS_DIR artifact.
bool WriteBitmap(const svg::RendererBitmap& bitmap, const std::filesystem::path& outputPath) {
  if (bitmap.empty()) {
    return false;
  }

  std::error_code error;
  std::filesystem::create_directories(outputPath.parent_path(), error);
  if (error) {
    return false;
  }
  return svg::RendererImageIO::writeRgbaPixelsToPngFile(outputPath.string().c_str(), bitmap.pixels,
                                                        bitmap.dimensions.x, bitmap.dimensions.y,
                                                        bitmap.rowBytes / 4u);
}

void WriteDiagnosticBitmap(const svg::RendererBitmap& bitmap, std::string_view filename) {
  // Best-effort developer-convenience copy: a shared temp dir may be
  // unwritable under a sandboxed/remote test runner, which must not fail the
  // test (the assertions below carry the real verification).
  (void)WriteBitmap(bitmap, StableOutputDir() / filename);
  const char* undeclaredOutputsDir = std::getenv("TEST_UNDECLARED_OUTPUTS_DIR");
  if (undeclaredOutputsDir != nullptr) {
    EXPECT_TRUE(WriteBitmap(bitmap, std::filesystem::path(undeclaredOutputsDir) / filename));
  }
}

std::shared_ptr<const FramePresentation> FrameForTiles(
    const GlTextureCache& textures, const ViewportState& viewport, Entity suppressed = entt::null,
    const std::optional<SelectTool::ActiveDragPreview>& active = std::nullopt,
    const std::optional<SelectTool::ActiveDragPreview>& represented = std::nullopt,
    std::uint64_t frameId = 1, bool includeChrome = false,
    PresentationDecorations decorations = {}) {
  EditorApp app;
  if (!app.loadFromString(
          R"(<svg xmlns="http://www.w3.org/2000/svg" width="320" height="220"/>)")) {
    return nullptr;
  }
  const auto capture = CapturedPresentation::Capture(
      app.document().document(), PresentationIdentity{.captureId = 1, .documentGeneration = 1}, {});
  auto tiles = textures.tiles();
  // This raster-consumer fixture receives already positioned tiles; pose resolution has its own
  // frozen-scene regressions in FramePresentation_tests.
  if (active.has_value()) {
    const Transform2d presentedFromCached =
        (represented.has_value() ? represented->documentFromCachedDocument.inverse()
                                 : Transform2d()) *
        active->documentFromCachedDocument;
    for (auto& tile : tiles) {
      if (tile.layerEntity == active->entity) {
        tile.documentFromCachedDocument = tile.documentFromCachedDocument * presentedFromCached;
      }
    }
  }
  const auto resources = FramePresentationTestAccess::resources(
      capture, std::move(tiles), textures.coverageDiagnostics(), capture, textures.overviewTiles());
  return FramePresentation::Build(
             resources,
             FramePresentationInput{.frameId = frameId,
                                    .viewport = viewport,
                                    .paneClipRect = Box2d(viewport.paneOrigin,
                                                          viewport.paneOrigin + viewport.paneSize),
                                    .documentIdentity = capture->identity(),
                                    .decorations = std::move(decorations),
                                    .suppressedLayerEntity = suppressed,
                                    .includeChrome = includeChrome})
      .frame;
}

svg::RendererBitmap CapturePresenterFrame(
    gui::EditorWindow* window, GlTextureCache* textures, Entity suppressedLayerEntity,
    std::optional<SelectTool::ActiveDragPreview> activePreview = std::nullopt,
    std::optional<SelectTool::ActiveDragPreview> displayedPreview = std::nullopt,
    bool documentPresentedDirectly = false, bool compositorTileOverlay = false,
    std::optional<double> liveZoomAheadOfPresentation = std::nullopt,
    const Vector2d& pan = Vector2d::Zero()) {
  ViewportState viewport;
  viewport.paneOrigin = Vector2d(0.0, 0.0);
  viewport.paneSize = Vector2d(kLogicalWidth, kLogicalHeight);
  viewport.documentViewBox = Box2d::FromXYWH(0.0, 0.0, static_cast<double>(kLogicalWidth),
                                             static_cast<double>(kLogicalHeight));
  viewport.devicePixelRatio = window->contentScale().x;
  viewport.zoom = 1.0;
  viewport.panDocPoint = Vector2d(0.0, 0.0);
  viewport.panScreenPoint = pan;

  FrameHistory frameHistory;
  frameHistory.push(1000.0f / 60.0f);
  const auto frame =
      FrameForTiles(*textures, viewport, suppressedLayerEntity, activePreview, displayedPreview);
  EXPECT_NE(frame, nullptr);
  RenderPanePresenter presenter;
  DocumentCompositeTextureView documentComposite;
#ifdef DONNER_EDITOR_WGPU
  FramebufferCheckerboardRenderer checkerboard(PresentationDevice(*window));
  svg::RendererGeode renderer(PresentationDevice(*window));

#else
  DocumentPresentationCompositor compositor;
  if (!documentPresentedDirectly && frame != nullptr) {
    documentComposite = compositor.compose(*frame);
  }
#endif

  window->beginFrame();
#ifdef DONNER_EDITOR_WGPU
  if (!documentPresentedDirectly && frame != nullptr) {
    window->setWgpuUnderlayRenderCallback([&](const gui::EditorWindowWgpuRenderTarget& target) {
      (void)DrawDocumentPresentationToFramebuffer(checkerboard, renderer, target, *frame);
    });
    documentPresentedDirectly = true;
  }
#endif
  ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
  ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f), ImGuiCond_Always);
  ImGui::SetNextWindowSize(
      ImVec2(static_cast<float>(kLogicalWidth), static_cast<float>(kLogicalHeight)),
      ImGuiCond_Always);
  constexpr ImGuiWindowFlags kWindowFlags =
      ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove |
      ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse |
      ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoBringToFrontOnFocus;
  ImGui::Begin("display-none-suppression-repro", nullptr,
               kWindowFlags | (documentPresentedDirectly ? ImGuiWindowFlags_NoBackground : 0));
  // `viewport` above is the transform the presented pixels are in. When the
  // caller asks for a live viewport that has run ahead of presentation - the
  // browser's worker surface lagging behind a zoom - the live viewport takes
  // the higher zoom and the presented one stays behind, exactly as the shell
  // hands them to the presenter.
  ViewportState liveViewport = viewport;
  if (liveZoomAheadOfPresentation.has_value()) {
    liveViewport.zoom = *liveZoomAheadOfPresentation;
  }
  presenter.render(RenderPanePresenterState{
      .viewport = liveViewport,
      .frameHistory = frameHistory,
      .presentation = frame,
      .contentRegion = Vector2d(kLogicalWidth, kLogicalHeight),
      .documentPresentedDirectly = documentPresentedDirectly,
      .documentComposite = documentComposite,
      .compositorTileOverlay = compositorTileOverlay,
  });
  ImGui::End();
  ImGui::PopStyleVar();
  auto pixels = window->endFrameAndReadPixels();
#ifdef DONNER_EDITOR_WGPU
  window->setWgpuUnderlayRenderCallback({});
#endif
  return pixels;
}

int CountVisibleDragPixels(const svg::RendererBitmap& bitmap) {
  if (bitmap.empty()) {
    return 0;
  }

  const double readbackFromLogicalX =
      static_cast<double>(bitmap.dimensions.x) / static_cast<double>(kLogicalWidth);
  const double readbackFromLogicalY =
      static_cast<double>(bitmap.dimensions.y) / static_cast<double>(kLogicalHeight);
  int count = 0;
  for (int logicalY = 50; logicalY < 116; ++logicalY) {
    const int y =
        static_cast<int>(std::lround(static_cast<double>(logicalY) * readbackFromLogicalY));
    for (int logicalX = 208; logicalX < 274; ++logicalX) {
      const int x =
          static_cast<int>(std::lround(static_cast<double>(logicalX) * readbackFromLogicalX));
      const std::size_t offset =
          static_cast<std::size_t>(y) * bitmap.rowBytes + static_cast<std::size_t>(x) * 4u;
      const int red = bitmap.pixels[offset + 0u];
      const int green = bitmap.pixels[offset + 1u];
      const int blue = bitmap.pixels[offset + 2u];
      if (blue > 180 && green > 100 && red < 80) {
        ++count;
      }
    }
  }
  return count;
}

std::array<std::uint8_t, 4> PixelAtLogical(const svg::RendererBitmap& bitmap, int logicalX,
                                           int logicalY) {
  const double readbackFromLogicalX =
      static_cast<double>(bitmap.dimensions.x) / static_cast<double>(kLogicalWidth);
  const double readbackFromLogicalY =
      static_cast<double>(bitmap.dimensions.y) / static_cast<double>(kLogicalHeight);
  const int x = static_cast<int>(std::lround(static_cast<double>(logicalX) * readbackFromLogicalX));
  const int y = static_cast<int>(std::lround(static_cast<double>(logicalY) * readbackFromLogicalY));
  const std::size_t offset =
      static_cast<std::size_t>(y) * bitmap.rowBytes + static_cast<std::size_t>(x) * 4u;
  return {bitmap.pixels[offset + 0u], bitmap.pixels[offset + 1u], bitmap.pixels[offset + 2u],
          bitmap.pixels[offset + 3u]};
}

TEST(RenderPanePresenterVisualReproTest, WritesDisplayNoneSuppressionScreenshots) {
  gui::EditorWindow window(gui::EditorWindowOptions{
      .title = "Display None Suppression UI Repro",
      .initialWidth = kLogicalWidth,
      .initialHeight = kLogicalHeight,
      .visible = false,
      .offscreen = true,
      .offscreenContentScale = 1.0,
      .clearColor = {0.08f, 0.09f, 0.10f, 1.0f},
      .enableFramebufferReadback = true,
  });
  if (!window.valid()) {
    GTEST_SKIP() << "Hidden editor window is unavailable on this host";
  }

  // Selection chrome is no longer drawn by the presenter (it is rendered by
  // Donner's OverlayRenderer straight onto the Geode framebuffer), so this
  // exercises the presenter's `display:none` drag-target tile suppression in
  // isolation: the hidden stale layer's tile must not occlude a different
  // selected drag target's tile.
  GlTextureCache actualTextures(PresentationDevice(window));
  actualTextures.initialize();
  actualTextures.uploadComposited(MakePreview(/*includeHiddenLayer=*/true));
  const svg::RendererBitmap actual =
      CapturePresenterFrame(&window, &actualTextures, kHiddenLayerEntity);
  WriteDiagnosticBitmap(actual, "actual_fixed_drag_target_visible.png");

  GlTextureCache expectedTextures(PresentationDevice(window));
  expectedTextures.initialize();
  expectedTextures.uploadComposited(MakePreview(/*includeHiddenLayer=*/false));
  const svg::RendererBitmap expected =
      CapturePresenterFrame(&window, &expectedTextures, entt::null);
  WriteDiagnosticBitmap(expected, "expected_visible_drag_target.png");

  const int actualVisiblePixels = CountVisibleDragPixels(actual);
  const int expectedVisiblePixels = CountVisibleDragPixels(expected);
  EXPECT_GT(actualVisiblePixels, 2500)
      << "The display:none suppression path should not hide a different selected drag target.";
  EXPECT_GT(expectedVisiblePixels, 2500)
      << "The expected screenshot should keep the selected drag target visible while the "
         "display:none layer is suppressed.";
}

TEST(RenderPanePresenterVisualReproTest, IntermediateCompositeReusesUnchangedPresentation) {
  gui::EditorWindow window(gui::EditorWindowOptions{
      .title = "Document Composite Cache Repro",
      .initialWidth = kLogicalWidth,
      .initialHeight = kLogicalHeight,
      .visible = false,
      .offscreen = true,
      .offscreenContentScale = 1.0,
      .enableFramebufferReadback = true,
  });
  if (!window.valid()) {
    GTEST_SKIP() << "Hidden editor window is unavailable on this host";
  }

  GlTextureCache textures(PresentationDevice(window));
  textures.initialize();
  textures.uploadComposited(MakePreview(/*includeHiddenLayer=*/true));

  ViewportState viewport;
  viewport.paneSize = Vector2d(kLogicalWidth, kLogicalHeight);
  viewport.documentViewBox = Box2d::FromXYWH(0.0, 0.0, static_cast<double>(kLogicalWidth),
                                             static_cast<double>(kLogicalHeight));
  viewport.panScreenPoint = Vector2d::Zero();
  viewport.panDocPoint = Vector2d::Zero();

  DocumentPresentationCompositor compositor;
  const DocumentCompositeTextureView first = compositor.compose(*FrameForTiles(textures, viewport));
  const DocumentCompositeTextureView second =
      compositor.compose(*FrameForTiles(textures, viewport));

#ifdef DONNER_EDITOR_WGPU
  EXPECT_EQ(first.texture, 0u);
  EXPECT_EQ(second.texture, 0u);
  EXPECT_EQ(compositor.compositionCountForTesting(), 0u);
  EXPECT_EQ(compositor.retainedBytes(), 0u);
#else
  ASSERT_NE(first.texture, 0u);
  EXPECT_EQ(second.texture, first.texture);
  EXPECT_EQ(compositor.compositionCountForTesting(), 1u)
      << "An unchanged UI frame must reuse the explicit document composite.";
  EXPECT_EQ(compositor.retainedBytes(),
            static_cast<std::uint64_t>(kLogicalWidth) * kLogicalHeight * 4u * 2u);

  viewport.panScreenPoint.x = 1.0;
  (void)compositor.compose(*FrameForTiles(textures, viewport));
  EXPECT_EQ(compositor.compositionCountForTesting(), 2u)
      << "A viewport change must invalidate the document composite.";
#endif
}

#ifndef DONNER_EDITOR_WGPU
svg::RendererBitmap ReadCompositeTexture(const DocumentCompositeTextureView& view) {
  svg::RendererBitmap bitmap = MakeBitmap(view.dimensions.x, view.dimensions.y, {0, 0, 0, 0});
  GLint previousTexture = 0;
  glGetIntegerv(GL_TEXTURE_BINDING_2D, &previousTexture);
  glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(view.texture));
  glGetTexImage(GL_TEXTURE_2D, 0, GL_RGBA, GL_UNSIGNED_BYTE, bitmap.pixels.data());
  glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(previousTexture));
  return bitmap;
}

PresentationDecorations PenHoverAt(double y) {
  PresentationDecorations result;
  result.penPreviewSegmentDoc =
      PathBuilder().moveTo(Vector2d(10.0, y)).lineTo(Vector2d(100.0, y)).build();
  return result;
}

svg::RendererBitmap CaptureSealedSoftwareFrame(gui::EditorWindow& window,
                                               std::shared_ptr<const FramePresentation> frame,
                                               DocumentCompositeTextureView composite) {
  window.beginFrame();
  ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
  ImGui::SetNextWindowPos(ImVec2(0, 0), ImGuiCond_Always);
  ImGui::SetNextWindowSize(ImVec2(kLogicalWidth, kLogicalHeight), ImGuiCond_Always);
  ImGui::Begin("software-admission", nullptr,
               ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove |
                   ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
  FrameHistory history;
  RenderPanePresenter presenter;
  presenter.render(RenderPanePresenterState{
      .viewport = frame->viewport(),
      .frameHistory = history,
      .presentation = std::move(frame),
      .contentRegion = Vector2d(kLogicalWidth, kLogicalHeight),
      .documentComposite = composite,
  });
  ImGui::End();
  ImGui::PopStyleVar();
  return window.endFrameAndReadPixels();
}

TEST(RenderPanePresenterVisualReproTest, FailedPaintUploadRetainsVisibleFrameAndChromeTogether) {
  gui::EditorWindow window(gui::EditorWindowOptions{
      .title = "Software Paint Admission",
      .initialWidth = kLogicalWidth,
      .initialHeight = kLogicalHeight,
      .visible = false,
      .offscreen = true,
      .offscreenContentScale = 1.0,
      .enableFramebufferReadback = true,
  });
  if (!window.valid()) {
    GTEST_SKIP() << "Hidden editor window is unavailable on this host";
  }
  GlTextureCache textures(PresentationDevice(window));
  textures.initialize();
  ASSERT_TRUE(textures.uploadComposited(MakePreview(false)));
  ViewportState viewport;
  viewport.paneSize = Vector2d(kLogicalWidth, kLogicalHeight);
  viewport.documentViewBox = Box2d::FromXYWH(0, 0, kLogicalWidth, kLogicalHeight);
  viewport.panDocPoint = Vector2d::Zero();
  viewport.panScreenPoint = Vector2d::Zero();
  EditorApp app;
  ASSERT_TRUE(
      app.loadFromString(R"(<svg xmlns="http://www.w3.org/2000/svg" width="320" height="220"/>)"));
  const auto capture = CapturedPresentation::Capture(
      app.document().document(),
      PresentationIdentity{.captureId = 1,
                           .documentGeneration = app.document().documentGeneration(),
                           .version = app.document().currentFrameVersion()},
      {});
  ASSERT_NE(capture, nullptr);
  RenderCoordinator coordinator;
  coordinator.compositedPresentation().notePreparedResources(
      FramePresentationTestAccess::resources(capture, textures.tiles()), entt::null, std::nullopt);
  SelectTool tool;
  DocumentPresentationCompositor compositor;
  DocumentCompositeTextureView composite;
  DocumentPresenter presenter([](auto) {});
  const auto present = [&] {
    composite = {};
    const auto frame = coordinator.buildFramePresentation(
        app, tool, viewport, Box2d(Vector2d::Zero(), viewport.paneSize),
        SelectionChromeDetail::Full, true, [&](const FramePresentation& candidate) {
          composite = compositor.compose(candidate);
          return composite.texture != 0;
        });
    EXPECT_NE(frame, nullptr);
    if (frame != nullptr && composite.texture == 0) {
      composite = compositor.compose(*frame);
    }
    EXPECT_TRUE(presenter.present(frame));
    return frame;
  };
  coordinator.setPenHoverChrome(PenHoverAt(20).penPreviewSegmentDoc, std::nullopt);
  const auto firstFrame = present();
  ASSERT_NE(firstFrame, nullptr);
  ASSERT_NE(composite.texture, 0u);
  const auto first = composite;
  const auto firstPixels = ReadCompositeTexture(first);
  const auto firstVisible = CaptureSealedSoftwareFrame(window, presenter.currentFrame(), composite);
  ASSERT_FALSE(firstVisible.empty());
  coordinator.setPenHoverChrome(PenHoverAt(30).penPreviewSegmentDoc, std::nullopt);
  compositor.failNextSoftwarePaintUploadForTesting();
  const auto retained = present();
  EXPECT_EQ(retained, firstFrame);
  EXPECT_EQ(presenter.currentFrame(), firstFrame);
  EXPECT_EQ(coordinator.framePresentation(), firstFrame);
  EXPECT_EQ(composite.texture, first.texture);
  EXPECT_EQ(compositor.compositionCountForTesting(), 1u);
  EXPECT_EQ(ReadCompositeTexture(first).pixels, firstPixels.pixels);
  const auto retainedVisible =
      CaptureSealedSoftwareFrame(window, presenter.currentFrame(), composite);
  EXPECT_EQ(retainedVisible.pixels, firstVisible.pixels);
  const auto recovered = present();
  ASSERT_NE(recovered, nullptr);
  EXPECT_NE(recovered, firstFrame);
  EXPECT_EQ(presenter.currentFrame(), recovered);
  EXPECT_EQ(compositor.compositionCountForTesting(), 2u);
  const auto recoveredVisible =
      CaptureSealedSoftwareFrame(window, presenter.currentFrame(), composite);
  EXPECT_NE(recoveredVisible.pixels, firstVisible.pixels);
  EXPECT_NE(ReadCompositeTexture(first).pixels, firstPixels.pixels);
  ViewportState oversized = viewport;
  oversized.paneSize.x = ViewportState::kMaxCanvasDim + 1.0;
  const auto oversizedFrame = FrameForTiles(textures, oversized, entt::null, std::nullopt,
                                            std::nullopt, 99, true, PenHoverAt(20));
  ASSERT_NE(oversizedFrame, nullptr);
  DocumentPresentationCompositor unusedCompositor;
  EXPECT_EQ(unusedCompositor.compose(*oversizedFrame).texture, 0u);
  EXPECT_EQ(unusedCompositor.retainedBytes(), 0u);
  EXPECT_EQ(unusedCompositor.compositionCountForTesting(), 0u);
  EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

TEST(RenderPanePresenterVisualReproTest, PaintUploadPreservesForeignUnpackStateAndPixels) {
  gui::EditorWindow window(gui::EditorWindowOptions{
      .title = "Software Paint Unpack State",
      .initialWidth = kLogicalWidth,
      .initialHeight = kLogicalHeight,
      .visible = false,
      .offscreen = true,
      .offscreenContentScale = 1.0,
  });
  if (!window.valid()) {
    GTEST_SKIP() << "Hidden editor window is unavailable on this host";
  }
  GlTextureCache textures(PresentationDevice(window));
  textures.initialize();
  ASSERT_TRUE(textures.uploadComposited(MakePreview(false)));
  ViewportState viewport;
  viewport.paneSize = Vector2d(kLogicalWidth, kLogicalHeight);
  viewport.documentViewBox = Box2d::FromXYWH(0, 0, kLogicalWidth, kLogicalHeight);
  viewport.panDocPoint = Vector2d::Zero();
  viewport.panScreenPoint = Vector2d::Zero();
  const auto frame = FrameForTiles(textures, viewport, entt::null, std::nullopt, std::nullopt, 1,
                                   true, PenHoverAt(20));
  ASSERT_NE(frame, nullptr);
  DocumentPresentationCompositor cleanCompositor;
  const auto clean = cleanCompositor.compose(*frame);
  ASSERT_NE(clean.texture, 0u);
  const auto expected = ReadCompositeTexture(clean);
  GLuint foreignBuffer = 0;
  glGenBuffers(1, &foreignBuffer);
  glBindBuffer(GL_PIXEL_UNPACK_BUFFER, foreignBuffer);
  glBufferData(GL_PIXEL_UNPACK_BUFFER, 16, nullptr, GL_STATIC_DRAW);
  glPixelStorei(GL_UNPACK_ROW_LENGTH, 7);
  glPixelStorei(GL_UNPACK_ALIGNMENT, 8);
  glPixelStorei(GL_UNPACK_SKIP_ROWS, 3);
  glPixelStorei(GL_UNPACK_SKIP_PIXELS, 2);
  DocumentPresentationCompositor compositor;
  const auto actual = compositor.compose(*frame);
  const std::array<std::pair<GLenum, GLint>, 5> expectedState = {{
      {GL_PIXEL_UNPACK_BUFFER_BINDING, static_cast<GLint>(foreignBuffer)},
      {GL_UNPACK_ROW_LENGTH, 7},
      {GL_UNPACK_ALIGNMENT, 8},
      {GL_UNPACK_SKIP_ROWS, 3},
      {GL_UNPACK_SKIP_PIXELS, 2},
  }};
  for (const auto& [name, expectedValue] : expectedState) {
    GLint value = 0;
    glGetIntegerv(name, &value);
    EXPECT_EQ(value, expectedValue) << name;
  }
  EXPECT_EQ(glGetError(), GL_NO_ERROR);
  glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
  glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
  glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
  glPixelStorei(GL_UNPACK_SKIP_ROWS, 0);
  glPixelStorei(GL_UNPACK_SKIP_PIXELS, 0);
  glDeleteBuffers(1, &foreignBuffer);
  ASSERT_NE(actual.texture, 0u);
  EXPECT_EQ(ReadCompositeTexture(actual).pixels, expected.pixels);
  EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

TEST(RenderPanePresenterVisualReproTest,
     PremultipliedTileCompositesWithoutDoublePremultiplication) {
  gui::EditorWindow window(gui::EditorWindowOptions{
      .title = "Premultiplied GL Tile Alpha",
      .initialWidth = kLogicalWidth,
      .initialHeight = kLogicalHeight,
      .visible = false,
      .offscreen = true,
      .offscreenContentScale = 1.0,
  });
  if (!window.valid()) {
    GTEST_SKIP() << "Hidden editor window is unavailable on this host";
  }

  auto makeTranslucentPreview = [](svg::AlphaType alphaType, std::array<std::uint8_t, 4> rgba) {
    RenderResult::CompositedPreview preview;
    RenderResult::CompositedTile tile;
    tile.id = "seg:0";
    tile.kind = RenderResult::CompositedTile::Kind::Segment;
    tile.generation = 1;
    tile.rasterCanvasSize = Vector2i(32, 32);
    tile.canvasOffsetDoc = Vector2d::Zero();
    tile.bitmapDimsDoc = Vector2d(32.0, 32.0);
    tile.bitmap.dimensions = Vector2i(32, 32);
    tile.bitmap.rowBytes = 32u * 4u;
    tile.bitmap.alphaType = alphaType;
    tile.bitmap.pixels.resize(32u * 32u * 4u);
    for (std::size_t i = 0; i < tile.bitmap.pixels.size(); i += 4u) {
      tile.bitmap.pixels[i] = rgba[0];
      tile.bitmap.pixels[i + 1u] = rgba[1];
      tile.bitmap.pixels[i + 2u] = rgba[2];
      tile.bitmap.pixels[i + 3u] = rgba[3];
    }
    preview.tiles.push_back(std::move(tile));
    return preview;
  };

  ViewportState viewport;
  viewport.paneSize = Vector2d(32.0, 32.0);
  viewport.documentViewBox = Box2d::FromXYWH(0.0, 0.0, 32.0, 32.0);
  viewport.panDocPoint = Vector2d::Zero();
  viewport.panScreenPoint = Vector2d::Zero();

  GlTextureCache straightTextures(PresentationDevice(window));
  straightTextures.initialize();
  ASSERT_TRUE(straightTextures.uploadComposited(
      makeTranslucentPreview(svg::AlphaType::Unpremultiplied, {200, 40, 40, 153})));
  const auto straightFrame = FrameForTiles(straightTextures, viewport, entt::null, std::nullopt,
                                           std::nullopt, 1, false, PresentationDecorations{});
  ASSERT_NE(straightFrame, nullptr);
  DocumentPresentationCompositor straightCompositor;
  const auto straightResult = straightCompositor.compose(*straightFrame);
  ASSERT_NE(straightResult.texture, 0u);
  const svg::RendererBitmap straightPixels = ReadCompositeTexture(straightResult);

  GlTextureCache premulTextures(PresentationDevice(window));
  premulTextures.initialize();
  ASSERT_TRUE(premulTextures.uploadComposited(
      makeTranslucentPreview(svg::AlphaType::Premultiplied, {120, 24, 24, 153})));
  const auto premulFrame = FrameForTiles(premulTextures, viewport, entt::null, std::nullopt,
                                         std::nullopt, 1, false, PresentationDecorations{});
  ASSERT_NE(premulFrame, nullptr);
  DocumentPresentationCompositor premulCompositor;
  const auto premulResult = premulCompositor.compose(*premulFrame);
  ASSERT_NE(premulResult.texture, 0u);
  const svg::RendererBitmap premulPixels = ReadCompositeTexture(premulResult);

  EXPECT_THAT(svg::test::PixelAt(premulPixels, 0, 0), svg::test::RgbaEq(200, 40, 40, 153));
  tests::CompareBitmapToBitmap(premulPixels, straightPixels,
                               "premultiplied_tile_without_double_premultiplication",
                               tests::PixelmatchIdentityParams());
  EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

TEST(RenderPanePresenterVisualReproTest, DeferredTileOpacityCompositesAtRequestedAlpha) {
  gui::EditorWindow window(gui::EditorWindowOptions{
      .title = "Deferred Tile Opacity",
      .initialWidth = kLogicalWidth,
      .initialHeight = kLogicalHeight,
      .visible = false,
      .offscreen = true,
      .offscreenContentScale = 1.0,
  });
  if (!window.valid()) {
    GTEST_SKIP() << "Hidden editor window is unavailable on this host";
  }

  auto makeTile = [](std::string id, RenderResult::CompositedTile::Kind kind,
                     svg::AlphaType alphaType, std::array<std::uint8_t, 4> rgba, double opacity) {
    RenderResult::CompositedTile tile;
    tile.id = std::move(id);
    tile.kind = kind;
    tile.generation = 1;
    tile.rasterCanvasSize = Vector2i(32, 32);
    tile.canvasOffsetDoc = Vector2d::Zero();
    tile.bitmapDimsDoc = Vector2d(32.0, 32.0);
    tile.opacity = opacity;
    tile.bitmap.dimensions = Vector2i(32, 32);
    tile.bitmap.rowBytes = 32u * 4u;
    tile.bitmap.alphaType = alphaType;
    tile.bitmap.pixels.resize(32u * 32u * 4u);
    for (std::size_t i = 0; i < tile.bitmap.pixels.size(); i += 4u) {
      tile.bitmap.pixels[i] = rgba[0];
      tile.bitmap.pixels[i + 1u] = rgba[1];
      tile.bitmap.pixels[i + 2u] = rgba[2];
      tile.bitmap.pixels[i + 3u] = rgba[3];
    }
    return tile;
  };

  RenderResult::CompositedPreview preview;
  preview.tiles.push_back(makeTile("seg:0", RenderResult::CompositedTile::Kind::Segment,
                                   svg::AlphaType::Unpremultiplied, {240, 240, 240, 255}, 1.0));
  preview.tiles.push_back(makeTile("layer:1", RenderResult::CompositedTile::Kind::Layer,
                                   svg::AlphaType::Premultiplied, {200, 100, 0, 255}, 0.5));

  ViewportState viewport;
  viewport.paneSize = Vector2d(32.0, 32.0);
  viewport.documentViewBox = Box2d::FromXYWH(0.0, 0.0, 32.0, 32.0);
  viewport.panDocPoint = Vector2d::Zero();
  viewport.panScreenPoint = Vector2d::Zero();

  GlTextureCache textures(PresentationDevice(window));
  textures.initialize();
  ASSERT_TRUE(textures.uploadComposited(preview));
  const auto frame = FrameForTiles(textures, viewport, entt::null, std::nullopt, std::nullopt, 1,
                                   false, PresentationDecorations{});
  ASSERT_NE(frame, nullptr);
  DocumentPresentationCompositor compositor;
  const auto result = compositor.compose(*frame);
  ASSERT_NE(result.texture, 0u);
  const svg::RendererBitmap pixels = ReadCompositeTexture(result);

  EXPECT_THAT(svg::test::PixelAt(pixels, 0, 0), svg::test::RgbaEq(220, 170, 120, 255));
  EXPECT_EQ(glGetError(), GL_NO_ERROR);
}
#endif

TEST(RenderPanePresenterVisualReproTest,
     ViewMenuCompositorTileOverlayRendersMetadataOverDirectPresentation) {
  gui::EditorWindow window(gui::EditorWindowOptions{
      .title = "Direct Presentation Compositor Tile Overlay Repro",
      .initialWidth = kLogicalWidth,
      .initialHeight = kLogicalHeight,
      .visible = false,
      .offscreen = true,
      .offscreenContentScale = 1.0,
      .clearColor = {0.08f, 0.09f, 0.10f, 1.0f},
      .enableFramebufferReadback = true,
  });
  if (!window.valid()) {
    GTEST_SKIP() << "Hidden editor window is unavailable on this host";
  }

  RenderResult::CompositedPreview preview;
  RenderResult::CompositedTile tile =
      MakeTile("layer:7", RenderResult::CompositedTile::Kind::Layer, kVisibleDragEntity,
               Vector2d(54.0, 44.0), Vector2d(78.0, 78.0), kVisibleDragLayer,
               /*isDragTarget=*/false);
  preview.tiles.push_back(std::move(tile));

  GlTextureCache textures(PresentationDevice(window));
  textures.initialize();
  textures.uploadComposited(preview);

  const svg::RendererBitmap withoutOverlay =
      CapturePresenterFrame(&window, &textures, entt::null, std::nullopt, std::nullopt,
                            /*documentPresentedDirectly=*/true,
                            /*compositorTileOverlay=*/false);

  MenuBarActions menuActions;
  menuActions.toggleCompositorTileOverlay = true;
  bool compositorTileOverlay = false;
  ApplyViewMenuToggleActions(menuActions, nullptr, nullptr, nullptr, &compositorTileOverlay);
  ASSERT_TRUE(compositorTileOverlay);
  const svg::RendererBitmap withOverlay =
      CapturePresenterFrame(&window, &textures, entt::null, std::nullopt, std::nullopt,
                            /*documentPresentedDirectly=*/true, compositorTileOverlay);

  ASSERT_FALSE(withoutOverlay.empty());
  ASSERT_FALSE(withOverlay.empty());
  int changedPixels = 0;
  for (std::size_t offset = 0; offset + 3u < withOverlay.pixels.size(); offset += 4u) {
    if (withOverlay.pixels[offset + 0u] != withoutOverlay.pixels[offset + 0u] ||
        withOverlay.pixels[offset + 1u] != withoutOverlay.pixels[offset + 1u] ||
        withOverlay.pixels[offset + 2u] != withoutOverlay.pixels[offset + 2u] ||
        withOverlay.pixels[offset + 3u] != withoutOverlay.pixels[offset + 3u]) {
      ++changedPixels;
    }
  }
  EXPECT_GT(changedPixels, 0)
      << "The View-menu compositor tile overlay must draw metadata-only worker tile bounds over "
         "the directly presented document surface.";
}

TEST(RenderPanePresenterVisualReproTest,
     CompositorTileOverlayFollowsPresentedPixelsWhenTheLiveViewportRunsAhead) {
  gui::EditorWindow window(gui::EditorWindowOptions{
      .title = "Compositor Tile Overlay Presented-Viewport Repro",
      .initialWidth = kLogicalWidth,
      .initialHeight = kLogicalHeight,
      .visible = false,
      .offscreen = true,
      .offscreenContentScale = 1.0,
      .clearColor = {0.08f, 0.09f, 0.10f, 1.0f},
      .enableFramebufferReadback = true,
  });
  if (!window.valid()) {
    GTEST_SKIP() << "Hidden editor window is unavailable on this host";
  }

  RenderResult::CompositedPreview preview;
  RenderResult::CompositedTile tile =
      MakeTile("layer:7", RenderResult::CompositedTile::Kind::Layer, kVisibleDragEntity,
               Vector2d(54.0, 44.0), Vector2d(78.0, 78.0), kVisibleDragLayer,
               /*isDragTarget=*/false);
  preview.tiles.push_back(std::move(tile));

  GlTextureCache textures(PresentationDevice(window));
  textures.initialize();
  textures.uploadComposited(preview);

  // A worker surface presents at 1x while the UI thread has already zoomed to
  // 2x. Document-space chrome drawn with the live transform lands at twice the
  // offset and twice the size, floating off the pixels it is annotating.
  constexpr double kLiveZoomAheadOfPresentation = 2.0;
  const svg::RendererBitmap withoutOverlay =
      CapturePresenterFrame(&window, &textures, entt::null, std::nullopt, std::nullopt,
                            /*documentPresentedDirectly=*/true, /*compositorTileOverlay=*/false,
                            kLiveZoomAheadOfPresentation);
  const svg::RendererBitmap withOverlay =
      CapturePresenterFrame(&window, &textures, entt::null, std::nullopt, std::nullopt,
                            /*documentPresentedDirectly=*/true, /*compositorTileOverlay=*/true,
                            kLiveZoomAheadOfPresentation);
  // Aligned baseline: the same overlay with the live viewport matching the
  // presented one. Its extent is this host's presented-tile far corner plus
  // whatever label overhang this host's text rendering produces, which makes
  // the divergence assertion below host-independent.
  const svg::RendererBitmap alignedWithoutOverlay =
      CapturePresenterFrame(&window, &textures, entt::null, std::nullopt, std::nullopt,
                            /*documentPresentedDirectly=*/true, /*compositorTileOverlay=*/false,
                            /*liveZoomAheadOfPresentation=*/1.0);
  const svg::RendererBitmap alignedWithOverlay =
      CapturePresenterFrame(&window, &textures, entt::null, std::nullopt, std::nullopt,
                            /*documentPresentedDirectly=*/true, /*compositorTileOverlay=*/true,
                            /*liveZoomAheadOfPresentation=*/1.0);
  ASSERT_FALSE(alignedWithoutOverlay.empty());
  ASSERT_FALSE(alignedWithOverlay.empty());
  ASSERT_EQ(alignedWithOverlay.pixels.size(), alignedWithoutOverlay.pixels.size());
  ASSERT_FALSE(withoutOverlay.empty());
  ASSERT_FALSE(withOverlay.empty());
  ASSERT_EQ(withOverlay.pixels.size(), withoutOverlay.pixels.size());

  const double readbackFromLogicalX =
      static_cast<double>(withOverlay.dimensions.x) / static_cast<double>(kLogicalWidth);
  const double readbackFromLogicalY =
      static_cast<double>(withOverlay.dimensions.y) / static_cast<double>(kLogicalHeight);
  int changedPixels = 0;
  double changedMaxLogicalX = 0.0;
  double changedMaxLogicalY = 0.0;
  for (int y = 0; y < withOverlay.dimensions.y; ++y) {
    for (int x = 0; x < withOverlay.dimensions.x; ++x) {
      const std::size_t offset =
          static_cast<std::size_t>(y) * withOverlay.rowBytes + static_cast<std::size_t>(x) * 4u;
      if (offset + 3u >= withOverlay.pixels.size()) {
        continue;
      }
      const bool changed = withOverlay.pixels[offset + 0u] != withoutOverlay.pixels[offset + 0u] ||
                           withOverlay.pixels[offset + 1u] != withoutOverlay.pixels[offset + 1u] ||
                           withOverlay.pixels[offset + 2u] != withoutOverlay.pixels[offset + 2u] ||
                           withOverlay.pixels[offset + 3u] != withoutOverlay.pixels[offset + 3u];
      if (!changed) {
        continue;
      }
      ++changedPixels;
      changedMaxLogicalX =
          std::max(changedMaxLogicalX, static_cast<double>(x) / readbackFromLogicalX);
      changedMaxLogicalY =
          std::max(changedMaxLogicalY, static_cast<double>(y) / readbackFromLogicalY);
    }
  }

  EXPECT_GT(changedPixels, 0) << "The compositor tile overlay must draw something at all.";

  double alignedMaxLogicalX = 0.0;
  double alignedMaxLogicalY = 0.0;
  int alignedChangedPixels = 0;
  for (int y = 0; y < alignedWithOverlay.dimensions.y; ++y) {
    for (int x = 0; x < alignedWithOverlay.dimensions.x; ++x) {
      const std::size_t offset = static_cast<std::size_t>(y) * alignedWithOverlay.rowBytes +
                                 static_cast<std::size_t>(x) * 4u;
      if (offset + 3u >= alignedWithOverlay.pixels.size()) {
        continue;
      }
      const bool changed =
          alignedWithOverlay.pixels[offset + 0u] != alignedWithoutOverlay.pixels[offset + 0u] ||
          alignedWithOverlay.pixels[offset + 1u] != alignedWithoutOverlay.pixels[offset + 1u] ||
          alignedWithOverlay.pixels[offset + 2u] != alignedWithoutOverlay.pixels[offset + 2u] ||
          alignedWithOverlay.pixels[offset + 3u] != alignedWithoutOverlay.pixels[offset + 3u];
      if (!changed) {
        continue;
      }
      ++alignedChangedPixels;
      alignedMaxLogicalX =
          std::max(alignedMaxLogicalX, static_cast<double>(x) / readbackFromLogicalX);
      alignedMaxLogicalY =
          std::max(alignedMaxLogicalY, static_cast<double>(y) / readbackFromLogicalY);
    }
  }
  ASSERT_GT(alignedChangedPixels, 0) << "The aligned baseline overlay must draw something at all.";

  // The tile covers document (54,44)-(132,122); drawn against the 2x live
  // viewport its annotations would land at roughly twice the offset and size.
  // The aligned baseline captures this host's exact presented extent including
  // label overhang, so the diverged render must match it within a couple of
  // pixels: chrome annotates pixels and must not move when only the live
  // viewport does.
  EXPECT_LE(changedMaxLogicalX, alignedMaxLogicalX + 2.0)
      << "Compositor tile overlay ran past the presented tile in x; it followed the live viewport "
         "instead of the transform the presented pixels were placed with.";
  EXPECT_LE(changedMaxLogicalY, alignedMaxLogicalY + 2.0)
      << "Compositor tile overlay ran past the presented tile in y; it followed the live viewport "
         "instead of the transform the presented pixels were placed with.";
}

TEST(RenderPanePresenterVisualReproTest, OverviewInfillDoesNotBleedThroughTransparentActiveTile) {
  gui::EditorWindow window(gui::EditorWindowOptions{
      .title = "Transparent Active Tile Overview Infill Repro",
      .initialWidth = kLogicalWidth,
      .initialHeight = kLogicalHeight,
      .visible = false,
      .offscreen = true,
      .offscreenContentScale = 1.0,
      .clearColor = {0.08f, 0.09f, 0.10f, 1.0f},
      .enableFramebufferReadback = true,
  });
  if (!window.valid()) {
    GTEST_SKIP() << "Hidden editor window is unavailable on this host";
  }

  RenderResult::CompositedPreview staleOverview;
  staleOverview.tiles.push_back(MakeTile(
      "full-canvas", RenderResult::CompositedTile::Kind::Segment, entt::null, Vector2d(0.0, 0.0),
      Vector2d(kLogicalWidth, kLogicalHeight), kHiddenStaleLayer, /*isDragTarget=*/false));

  RenderResult::CompositedPreview transparentActive;
  transparentActive.tiles.push_back(MakeTile(
      "full-canvas", RenderResult::CompositedTile::Kind::Segment, entt::null, Vector2d(0.0, 0.0),
      Vector2d(kLogicalWidth, kLogicalHeight), {0, 0, 0, 0}, /*isDragTarget=*/false));

  GlTextureCache textures(PresentationDevice(window));
  textures.initialize();
  textures.uploadCompositedOverview(staleOverview,
                                    RasterViewportForTest(/*viewportBounded=*/false));
  textures.uploadComposited(transparentActive, RasterViewportForTest(/*viewportBounded=*/true));
  ASSERT_TRUE(textures.activeTilesViewportBounded());
  ASSERT_FALSE(textures.overviewTiles().empty());

  const svg::RendererBitmap actual = CapturePresenterFrame(&window, &textures, entt::null);
  WriteDiagnosticBitmap(actual, "actual_transparent_active_overview_infill.png");

  ASSERT_FALSE(actual.empty());
  const std::array<std::uint8_t, 4> center =
      PixelAtLogical(actual, kLogicalWidth / 2, kLogicalHeight / 2);
  EXPECT_THAT(center, Rgba(Lt(100), Lt(100), Lt(100), Eq(255)))
      << "A transparent current tile must reveal the checkerboard, not stale red overview pixels.";
}

TEST(RenderPanePresenterVisualReproTest, OverviewInfillDoesNotBleedThroughOldDragTargetBounds) {
  gui::EditorWindow window(gui::EditorWindowOptions{
      .title = "Drag Target Overview Infill Repro",
      .initialWidth = kLogicalWidth,
      .initialHeight = kLogicalHeight,
      .visible = false,
      .offscreen = true,
      .offscreenContentScale = 1.0,
      .clearColor = {0.08f, 0.09f, 0.10f, 1.0f},
      .enableFramebufferReadback = true,
  });
  if (!window.valid()) {
    GTEST_SKIP() << "Hidden editor window is unavailable on this host";
  }

  RenderResult::CompositedPreview staleOverview;
  staleOverview.tiles.push_back(MakeTile(
      "full-canvas", RenderResult::CompositedTile::Kind::Segment, entt::null, Vector2d(0.0, 0.0),
      Vector2d(kLogicalWidth, kLogicalHeight), kHiddenStaleLayer, /*isDragTarget=*/false));

  RenderResult::CompositedPreview activeDragTile;
  activeDragTile.tiles.push_back(
      MakeTile("layer:7", RenderResult::CompositedTile::Kind::Layer, kVisibleDragEntity,
               Vector2d(0.0, 0.0), Vector2d(kLogicalWidth, kLogicalHeight), kVisibleDragLayer,
               /*isDragTarget=*/true));

  GlTextureCache textures(PresentationDevice(window));
  textures.initialize();
  textures.uploadCompositedOverview(staleOverview,
                                    RasterViewportForTest(/*viewportBounded=*/false));
  textures.uploadComposited(activeDragTile, RasterViewportForTest(/*viewportBounded=*/true));
  ASSERT_TRUE(textures.activeTilesViewportBounded());
  ASSERT_FALSE(textures.overviewTiles().empty());

  const SelectTool::ActiveDragPreview activePreview{
      .entity = kVisibleDragEntity,
      .translation = Vector2d(80.0, 0.0),
      .documentFromCachedDocument = Transform2d::Translate(Vector2d(80.0, 0.0)),
      .dragGeneration = 1,
  };
  const SelectTool::ActiveDragPreview displayedPreview{
      .entity = kVisibleDragEntity,
      .translation = Vector2d::Zero(),
      .documentFromCachedDocument = Transform2d(),
      .dragGeneration = 1,
  };

  const svg::RendererBitmap actual =
      CapturePresenterFrame(&window, &textures, entt::null, activePreview, displayedPreview);
  WriteDiagnosticBitmap(actual, "actual_drag_target_old_bounds_overview_infill.png");

  ASSERT_FALSE(actual.empty());
  const std::array<std::uint8_t, 4> oldLeftEdge = PixelAtLogical(actual, 40, kLogicalHeight / 2);
  EXPECT_THAT(oldLeftEdge, Rgba(Lt(100), Lt(100), Lt(100), Eq(255)))
      << "Overview infill must not redraw stale drag-target pixels at the old background "
         "position while the active tile is presented at the live drag position.";
}

/// The presented picture of an active tile in \p activeRect and an overview of the whole document.
svg::RendererBitmap CaptureActiveBesideOverview(gui::EditorWindow* window, const Box2d& activeRect,
                                                std::uint8_t alpha, const Vector2d& pan) {
  RenderResult::CompositedPreview overview;
  overview.tiles.push_back(MakeTile("overview", RenderResult::CompositedTile::Kind::Segment,
                                    entt::null, Vector2d::Zero(),
                                    Vector2d(kLogicalWidth, kLogicalHeight), {224, 67, 57, alpha},
                                    /*isDragTarget=*/false));
  RenderResult::CompositedPreview active;
  active.tiles.push_back(MakeTile("active", RenderResult::CompositedTile::Kind::Segment, entt::null,
                                  activeRect.topLeft, activeRect.size(), {33, 150, 243, alpha},
                                  /*isDragTarget=*/false));
  EditorRasterViewport activeRaster = RasterViewportForTest(/*viewportBounded=*/true);
  activeRaster.documentRect = activeRect;
  activeRaster.outputSizePx = active.tiles.front().bitmapDimsPx;

  GlTextureCache textures(PresentationDevice(*window));
  textures.initialize();
  textures.uploadCompositedOverview(overview, RasterViewportForTest(/*viewportBounded=*/false));
  textures.uploadComposited(active, activeRaster);
  return CapturePresenterFrame(window, &textures, entt::null, std::nullopt, std::nullopt,
                               /*documentPresentedDirectly=*/false,
                               /*compositorTileOverlay=*/false,
                               /*liveZoomAheadOfPresentation=*/std::nullopt, pan);
}

/// Opacity of the tiles, content scale of the window, and pan in logical pixels. Every pan puts the
/// four edges of the active tile between pixels.
struct OverviewSeamCase {
  std::uint8_t alpha;
  double scale;
  Vector2d pan;

  friend std::ostream& operator<<(std::ostream& os, const OverviewSeamCase& value) {
    return os << "alpha " << int{value.alpha} << ", scale " << value.scale << ", pan " << value.pan;
  }
};

class OverviewSeamTest : public testing::TestWithParam<OverviewSeamCase> {};

TEST_P(OverviewSeamTest, OverviewFillsUpToTheActiveTile) {
  const auto& [alpha, scale, pan] = GetParam();
  gui::EditorWindow window(gui::EditorWindowOptions{
      .title = "Overview Beside Active Tile",
      .initialWidth = kLogicalWidth,
      .initialHeight = kLogicalHeight,
      .visible = false,
      .offscreen = true,
      .offscreenContentScale = scale,
      .clearColor = {0.08f, 0.09f, 0.10f, 1.0f},
      .enableFramebufferReadback = true,
  });
  if (!window.valid()) {
    GTEST_SKIP() << "Hidden editor window is unavailable on this host";
  }

  const Box2d activeRect = Box2d::FromXYWH(40.0, 30.0, 160.0, 110.0);
  // Outside the pane on the right, so that this picture shows the overview alone.
  const Box2d unseenRect = Box2d::FromXYWH(kLogicalWidth, 0.0, 10.0, 10.0);
  const svg::RendererBitmap activeOnly = CaptureActiveBesideOverview(
      &window, Box2d::FromXYWH(0.0, 0.0, kLogicalWidth, kLogicalHeight), alpha, pan);
  const svg::RendererBitmap overviewOnly =
      CaptureActiveBesideOverview(&window, unseenRect, alpha, pan);
  const svg::RendererBitmap both = CaptureActiveBesideOverview(&window, activeRect, alpha, pan);
  ASSERT_THAT(both.dimensions, Eq(Vector2i(static_cast<int>(kLogicalWidth * scale),
                                           static_cast<int>(kLogicalHeight * scale))));
  ASSERT_THAT(activeOnly.dimensions, Eq(both.dimensions));
  ASSERT_THAT(overviewOnly.dimensions, Eq(both.dimensions));
  ASSERT_THAT(activeOnly.rowBytes, Eq(overviewOnly.rowBytes));
  ASSERT_THAT(PixelAtLogical(activeOnly, 100, 80),
              testing::Ne(PixelAtLogical(overviewOnly, 100, 80)));

  // The whole pixels of the active tile come from the first picture, and all others from the
  // second.
  const Vector2d topLeft = (activeRect.topLeft + pan) * scale;
  const Vector2d bottomRight = (activeRect.bottomRight + pan) * scale;
  svg::RendererBitmap expected = overviewOnly;
  const auto left = static_cast<std::size_t>(std::ceil(topLeft.x)) * 4u;
  const auto right = static_cast<std::size_t>(std::floor(bottomRight.x)) * 4u;
  for (auto y = static_cast<std::size_t>(std::ceil(topLeft.y)); y < std::floor(bottomRight.y);
       ++y) {
    const auto row =
        activeOnly.pixels.begin() + static_cast<std::ptrdiff_t>(y * activeOnly.rowBytes);
    std::copy(row + static_cast<std::ptrdiff_t>(left), row + static_cast<std::ptrdiff_t>(right),
              expected.pixels.begin() + static_cast<std::ptrdiff_t>(y * expected.rowBytes + left));
  }
  tests::CompareBitmapToBitmap(
      both, expected,
      "overview_beside_active_" + std::to_string(alpha) + "_" + std::to_string(scale),
      tests::PixelmatchIdentityParams());
}

INSTANTIATE_TEST_SUITE_P(EdgesBetweenPixels, OverviewSeamTest,
                         testing::Values(OverviewSeamCase{255, 1.0, Vector2d(0.25, 0.25)},
                                         OverviewSeamCase{128, 1.0, Vector2d(-0.25, 0.75)},
                                         OverviewSeamCase{255, 1.25, Vector2d(-0.25, 0.75)},
                                         OverviewSeamCase{128, 1.25, Vector2d(0.25, 0.25)}));

TEST(RenderPanePresenterVisualReproTest, RotatedDragTileUsesItsQuadInsteadOfAxisAlignedBounds) {
  gui::EditorWindow window(gui::EditorWindowOptions{
      .title = "Rotated Drag Tile Repro",
      .initialWidth = kLogicalWidth,
      .initialHeight = kLogicalHeight,
      .visible = false,
      .offscreen = true,
      .offscreenContentScale = 1.0,
      .clearColor = {0.08f, 0.09f, 0.10f, 1.0f},
      .enableFramebufferReadback = true,
  });
  if (!window.valid()) {
    GTEST_SKIP() << "Hidden editor window is unavailable on this host";
  }

  RenderResult::CompositedPreview preview;
  preview.tiles.push_back(MakeTile("layer:7", RenderResult::CompositedTile::Kind::Layer,
                                   kVisibleDragEntity, Vector2d(100.0, 90.0), Vector2d(80.0, 40.0),
                                   kVisibleDragLayer,
                                   /*isDragTarget=*/true));

  GlTextureCache textures(PresentationDevice(window));
  textures.initialize();
  textures.uploadComposited(preview, RasterViewportForTest(/*viewportBounded=*/false));

  const Vector2d center(140.0, 110.0);
  const Transform2d rotation = Transform2d::Translate(-center) *
                               Transform2d::Rotate(MathConstants<double>::kHalfPi * 0.5) *
                               Transform2d::Translate(center);
  const SelectTool::ActiveDragPreview activePreview{
      .entity = kVisibleDragEntity,
      .documentFromCachedDocument = rotation,
      .dragGeneration = 1,
  };
  const SelectTool::ActiveDragPreview displayedPreview{
      .entity = kVisibleDragEntity,
      .documentFromCachedDocument = Transform2d(),
      .dragGeneration = 1,
  };

  const svg::RendererBitmap actual =
      CapturePresenterFrame(&window, &textures, entt::null, activePreview, displayedPreview);
  WriteDiagnosticBitmap(actual, "actual_rotated_drag_tile.png");

  ASSERT_FALSE(actual.empty());
  EXPECT_THAT(PixelAtLogical(actual, 140, 110),
              Rgba(Lt(80), testing::Gt(100), testing::Gt(180), Eq(255)))
      << "The center of the rotated tile remains visible";
  EXPECT_THAT(PixelAtLogical(actual, 100, 70),
              testing::Not(Rgba(Lt(80), testing::Gt(100), testing::Gt(180), Eq(255))))
      << "A rotated tile must not stretch its pixels across the empty corner of its AABB";
}

// --- Performance overlay (FPS pill and full frame/memory graph) ---

gui::EditorWindowOptions PerfOverlayWindowOptions(const char* title) {
  return gui::EditorWindowOptions{
      .title = title,
      .initialWidth = kLogicalWidth,
      .initialHeight = kLogicalHeight,
      .visible = false,
      .offscreen = true,
      .offscreenContentScale = 1.0,
      .clearColor = {0.08f, 0.09f, 0.10f, 1.0f},
      .enableFramebufferReadback = true,
  };
}

/// Render one presenter frame with an explicit frame history and perf overlay
/// mode, returning the readback pixels.
svg::RendererBitmap CapturePerfOverlayFrame(gui::EditorWindow* window, GlTextureCache* textures,
                                            const FrameHistory& frameHistory,
                                            PerfOverlayMode perfOverlayMode) {
  ViewportState viewport;
  viewport.paneOrigin = Vector2d(0.0, 0.0);
  viewport.paneSize = Vector2d(kLogicalWidth, kLogicalHeight);
  viewport.documentViewBox = Box2d::FromXYWH(0.0, 0.0, static_cast<double>(kLogicalWidth),
                                             static_cast<double>(kLogicalHeight));
  viewport.devicePixelRatio = 1.0;
  viewport.zoom = 1.0;
  viewport.panDocPoint = Vector2d(0.0, 0.0);
  viewport.panScreenPoint = Vector2d(0.0, 0.0);

  const std::optional<SelectionChromeSnapshot> noOverlaySnapshot;
  const std::optional<SelectTool::ActiveDragPreview> noPreview;
  RenderPanePresenter presenter;

  window->beginFrame();
  ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
  ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f), ImGuiCond_Always);
  ImGui::SetNextWindowSize(
      ImVec2(static_cast<float>(kLogicalWidth), static_cast<float>(kLogicalHeight)),
      ImGuiCond_Always);
  constexpr ImGuiWindowFlags kWindowFlags =
      ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove |
      ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse |
      ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoBringToFrontOnFocus;
  ImGui::Begin("perf-overlay-repro", nullptr, kWindowFlags);
  presenter.render(RenderPanePresenterState{
      .viewport = viewport,
      .frameHistory = frameHistory,
      .presentation = FrameForTiles(*textures, viewport),
      .contentRegion = Vector2d(kLogicalWidth, kLogicalHeight),
      // Match the editor's direct-presentation path: without it, an empty tile
      // set early-returns from render() before the perf overlay is drawn.
      .documentPresentedDirectly = true,
      .perfOverlayMode = perfOverlayMode,
  });
  ImGui::End();
  ImGui::PopStyleVar();
  return window->endFrameAndReadPixels();
}

/// Count pixels in a logical-coordinate rect for which @p predicate holds.
template <typename Predicate>
int CountPixelsWhere(const svg::RendererBitmap& bitmap, int left, int top, int right, int bottom,
                     Predicate predicate) {
  if (bitmap.empty()) {
    return 0;
  }
  int count = 0;
  for (int logicalY = top; logicalY < bottom; ++logicalY) {
    for (int logicalX = left; logicalX < right; ++logicalX) {
      const std::array<std::uint8_t, 4> px = PixelAtLogical(bitmap, logicalX, logicalY);
      if (predicate(px[0], px[1], px[2])) {
        ++count;
      }
    }
  }
  return count;
}

bool IsBudgetMissRed(int r, int g, int b) {
  return r > 180 && g < 90 && b < 90;
}

bool IsBackendCyan(int r, int g, int b) {
  return r < 80 && g > 150 && b > 170;
}

bool IsRenderBucketBlue(int r, int g, int b) {
  return r < 90 && g > 110 && g < 160 && b > 200;
}

bool IsUiBucketGreen(int r, int g, int b) {
  return r < 60 && g > 130 && b > 90 && b < 140;
}

bool IsHostOrRetiredOrange(int r, int g, int b) {
  return r > 170 && g > 110 && g < 160 && b < 40;
}

bool IsTilesBucketPurple(int r, int g, int b) {
  return r > 120 && r < 170 && g > 110 && g < 160 && b > 200;
}

bool IsBrightReadoutText(int r, int g, int b) {
  (void)g;
  (void)b;
  // Every FrameReadoutColor variant (white, red, orange) has a bright red channel.
  return r > 180;
}

TEST(RenderPanePresenterVisualReproTest, FpsPillDrawsReadoutInBottomRightCorner) {
  gui::EditorWindow window(PerfOverlayWindowOptions("Perf Overlay FPS Pill Repro"));
  if (!window.valid()) {
    GTEST_SKIP() << "Hidden editor window is unavailable on this host";
  }

  GlTextureCache textures(PresentationDevice(window));
  textures.initialize();

  FrameHistory history;
  for (int i = 0; i < 30; ++i) {
    history.push(4.0f);
  }

  const svg::RendererBitmap off =
      CapturePerfOverlayFrame(&window, &textures, history, PerfOverlayMode::Off);
  const svg::RendererBitmap pill =
      CapturePerfOverlayFrame(&window, &textures, history, PerfOverlayMode::FpsPill);
  WriteDiagnosticBitmap(pill, "perf_overlay_fps_pill.png");
  ASSERT_FALSE(off.empty());
  ASSERT_FALSE(pill.empty());

  // The pill anchors to the bottom-right corner and draws a bright FPS/ms
  // readout; with the overlay off the same corner stays dark.
  const int pillText = CountPixelsWhere(pill, kLogicalWidth - 120, kLogicalHeight - 35,
                                        kLogicalWidth, kLogicalHeight, IsBrightReadoutText);
  const int offText = CountPixelsWhere(off, kLogicalWidth - 120, kLogicalHeight - 35, kLogicalWidth,
                                       kLogicalHeight, IsBrightReadoutText);
  EXPECT_GT(pillText, 20) << "FPS pill mode should draw a bright readout in the corner.";
  EXPECT_EQ(offText, 0) << "Off mode must not draw any perf overlay.";
}

TEST(RenderPanePresenterVisualReproTest, FullGraphMarksBudgetMissesAndWorkerSamples) {
  gui::EditorWindow window(PerfOverlayWindowOptions("Perf Overlay Frame Graph Repro"));
  if (!window.valid()) {
    GTEST_SKIP() << "Hidden editor window is unavailable on this host";
  }

  GlTextureCache textures(PresentationDevice(window));
  textures.initialize();

  // Fast frames: all under the 120 Hz budget, no worker samples.
  FrameHistory fastHistory;
  for (int i = 0; i < 60; ++i) {
    fastHistory.push(4.0f);
  }

  // Slow frames: over the 60 Hz budget with profiled buckets, and worker
  // samples both in a consecutive run (line segments) and isolated (dot).
  FrameHistory slowHistory;
  for (int i = 0; i < 60; ++i) {
    slowHistory.push(20.0f);
    FrameCostBreakdown cost;
    cost.mainFrame.renderPaneMs = 5.0;
    cost.mainFrame.layoutMs = 4.0;
    cost.hostFrame.beginFrameMs = 3.0;
    slowHistory.setLatestFrameCost(cost);
    if (i >= 20 && i < 40) {
      // Consecutive run: connected line. 25 ms places the line in the clear
      // region above the stacked bars so it is not diluted by them.
      slowHistory.setLatestBackendMs(25.0f);
    } else if (i == 50) {
      slowHistory.setLatestBackendMs(25.0f);  // Isolated sample: single dot.
    }
  }

  const svg::RendererBitmap fast =
      CapturePerfOverlayFrame(&window, &textures, fastHistory, PerfOverlayMode::FullGraph);
  const svg::RendererBitmap slow =
      CapturePerfOverlayFrame(&window, &textures, slowHistory, PerfOverlayMode::FullGraph);
  WriteDiagnosticBitmap(slow, "perf_overlay_full_graph_budget_miss.png");
  ASSERT_FALSE(fast.empty());
  ASSERT_FALSE(slow.empty());

  // Budget-miss markers are drawn only above bars that exceed the 60 Hz budget.
  const int slowMissPixels =
      CountPixelsWhere(slow, 0, 0, kLogicalWidth, kLogicalHeight, IsBudgetMissRed);
  const int fastMissPixels =
      CountPixelsWhere(fast, 0, 0, kLogicalWidth, kLogicalHeight, IsBudgetMissRed);
  EXPECT_GT(slowMissPixels, 40) << "Over-budget frames must draw red budget-miss markers.";
  EXPECT_LT(fastMissPixels, slowMissPixels / 4)
      << "Under-budget frames must not draw budget-miss markers.";

  // The worker overlay draws cyan only where backend samples landed.
  const int slowBackendPixels =
      CountPixelsWhere(slow, 0, 0, kLogicalWidth, kLogicalHeight, IsBackendCyan);
  const int fastBackendPixels =
      CountPixelsWhere(fast, 0, 0, kLogicalWidth, kLogicalHeight, IsBackendCyan);
  EXPECT_GT(slowBackendPixels, 10) << "Non-zero worker samples must draw the cyan overlay.";
  EXPECT_EQ(fastBackendPixels, 0) << "Frames without worker samples must not draw the overlay.";

  // Profiled frame-cost buckets stack as distinct colors inside the graph.
  EXPECT_GT(CountPixelsWhere(slow, 0, 0, kLogicalWidth, kLogicalHeight, IsRenderBucketBlue), 20)
      << "The main-render bucket should be visible in the stacked graph.";
  EXPECT_GT(CountPixelsWhere(slow, 0, 0, kLogicalWidth, kLogicalHeight, IsUiBucketGreen), 20)
      << "The UI bucket should be visible in the stacked graph.";
  EXPECT_GT(CountPixelsWhere(slow, 0, 0, kLogicalWidth, kLogicalHeight, IsHostOrRetiredOrange), 20)
      << "The host bucket should be visible in the stacked graph.";
}

TEST(RenderPanePresenterVisualReproTest, FullGraphStacksMemoryBucketsWithPeakLine) {
  gui::EditorWindow window(PerfOverlayWindowOptions("Perf Overlay Memory Graph Repro"));
  if (!window.valid()) {
    GTEST_SKIP() << "Hidden editor window is unavailable on this host";
  }

  GlTextureCache textures(PresentationDevice(window));
  textures.initialize();

  constexpr std::uint64_t kMiB = 1024u * 1024u;
  FrameHistory history;
  for (int i = 0; i < 60; ++i) {
    history.push(4.0f);
    FrameMemorySample memory;
    memory.activeTileBytes = 100u * kMiB;
    memory.overviewTileBytes = 20u * kMiB;
    memory.retiredBytes = 50u * kMiB;
    memory.totalTrackedBytes = 220u * kMiB;  // 50 MiB of untracked-bucket overhead.
    memory.peakTrackedBytes = 240u * kMiB;
    history.setLatestMemorySample(memory);
  }

  const svg::RendererBitmap graph =
      CapturePerfOverlayFrame(&window, &textures, history, PerfOverlayMode::FullGraph);
  WriteDiagnosticBitmap(graph, "perf_overlay_memory_graph.png");
  ASSERT_FALSE(graph.empty());

  // Tile bytes stack in purple; retired bytes in orange. The frame graph above
  // has no profiled buckets here (frames carry no cost breakdown), so any
  // orange comes from the memory graph's retired segment.
  EXPECT_GT(CountPixelsWhere(graph, 0, 0, kLogicalWidth, kLogicalHeight, IsTilesBucketPurple), 40)
      << "Active plus overview tile bytes should render as the purple memory bucket.";
  EXPECT_GT(CountPixelsWhere(graph, 0, 0, kLogicalWidth, kLogicalHeight, IsHostOrRetiredOrange), 20)
      << "Retired texture bytes should render as the orange memory bucket.";
}

}  // namespace
}  // namespace donner::editor
