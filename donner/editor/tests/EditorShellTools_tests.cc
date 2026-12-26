#define IMGUI_DEFINE_MATH_OPERATORS
#include "donner/editor/tests/EditorShellTestFixture.h"

namespace donner::editor {

namespace {

bool RasterRectHasPositiveExtent(const Box2d& rect, const Vector2i& pixels) {
  return rect.width() > 0.0 && rect.height() > 0.0 && pixels.x > 0 && pixels.y > 0;
}

bool RasterCoversVisibleRect(const Box2d& rect, const Box2d& visible) {
  return visible.width() > 0.0 && visible.height() > 0.0 && rect.contains(visible.topLeft) &&
         rect.contains(visible.bottomRight);
}

bool CachedRasterCoversVisibleArtboard(EditorShell& shell, const ViewportState& viewport,
                                       bool requireRequestedDensity) {
  const auto frame = EditorShellTestAccess::Coordinator(shell).framePresentation();
  if (frame == nullptr || frame->tiles().empty()) {
    return false;
  }
  const Box2d pane = viewport.screenToDocument(
      Box2d(viewport.paneOrigin, viewport.paneOrigin + viewport.paneSize));
  const Box2d visible(
      Vector2d(std::max(pane.topLeft.x, viewport.documentViewBox.topLeft.x),
               std::max(pane.topLeft.y, viewport.documentViewBox.topLeft.y)),
      Vector2d(std::min(pane.bottomRight.x, viewport.documentViewBox.bottomRight.x),
               std::min(pane.bottomRight.y, viewport.documentViewBox.bottomRight.y)));
  const Box2d rect = frame->rasterDocumentRect();
  const Vector2i pixels = frame->rasterOutputSizePx();
  if (!RasterRectHasPositiveExtent(rect, pixels) || !RasterCoversVisibleRect(rect, visible)) {
    return false;
  }
  if (!requireRequestedDensity) {
    return true;
  }
  const EditorRasterViewport raster = viewport.rasterViewport();
  const Vector2d requiredScale(raster.outputSizePx.x / raster.documentRect.width(),
                               raster.outputSizePx.y / raster.documentRect.height());
  return pixels.x / rect.width() == requiredScale.x && pixels.y / rect.height() == requiredScale.y;
}

}  // namespace

TEST(EditorShellTest, SharedDefinitionFocusDimsOtherArtworkAndKeepsInstancesBright) {
  gui::EditorWindow window(TestWindowOptions({
      .title = "Shared definition focus pixels",
      .initialWidth = 960,
      .initialHeight = 720,
      .forceOffscreenRenderTarget = true,
      .enableFramebufferReadback = true,
  }));
  if (!window.valid()) {
    GTEST_SKIP() << "Framebuffer readback is unavailable on this host";
  }
  constexpr std::string_view source = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="320" height="200">
      <defs><g id="tile"><rect width="50" height="45" rx="8" fill="#ffc246"/></g></defs>
      <use id="first" x="30" y="90" href="#tile"/>
      <use id="second" x="210" y="90" href="#tile"/>
      <rect x="120" y="90" width="50" height="45" rx="8" fill="#ffc246"/>
    </svg>)svg";
  EditorShell shell(window, OptionsWithSource(source));
  auto& app = EditorShellTestAccess::App(shell);
  const auto first = app.document().document().querySelector("#first");
  ASSERT_THAT(first, testing::Ne(std::nullopt));

  for (const tests::HangGuard guard; guard.active();) {
    RunShellFrame(window, shell);
    if (CachedRasterCoversVisibleArtboard(shell, shell.viewportForReadback(),
                                          /*requireRequestedDensity=*/false) &&
        !EditorShellTestAccess::RendererBusy(shell)) {
      break;
    }
  }
  ASSERT_TRUE(CachedRasterCoversVisibleArtboard(shell, shell.viewportForReadback(),
                                                /*requireRequestedDensity=*/false));
  const auto viewport = shell.viewportForReadback();
  const auto before = CaptureShellFrame(window, shell, /*contentOnly=*/false);
  ASSERT_FALSE(before.empty());
  const auto pointerFrame = [&](Vector2d point, bool down) {
    const auto screen = shell.viewportForReadback().documentToScreen(point);
    gui::EditorWindowInputOverride input{.mousePosition = screen};
    input.mouseDown[0] = down;
    ExpectPresentationSlot(window);
    window.beginFrameWithInput(input);
    shell.runFrame();
    window.endFrame();
  };
  const auto click = [&](Vector2d point) {
    pointerFrame(point, true);
    pointerFrame(point, false);
  };
  click(Vector2d(52, 110));
  click(Vector2d(52, 110));
  for (const tests::HangGuard guard; !app.focusedUse() && guard.active();) {
    pointerFrame(Vector2d(52, 110), false);
  }
  ASSERT_THAT(app.focusedUse(), testing::Optional(*first));
  const auto isolated = CaptureShellFrame(window, shell, /*contentOnly=*/false);
  ASSERT_FALSE(isolated.empty());

  const auto crop = [&](const svg::RendererBitmap& bitmap, double x) {
    return CropDocumentRect(bitmap, viewport, window.displayScale(), Box2d::FromXYWH(x, 104, 9, 9));
  };
  for (double x : {48.0, 228.0}) {
    SCOPED_TRACE(x);
    const auto original = crop(before, x);
    const auto focused = crop(isolated, x);
    ASSERT_FALSE(original.empty());
    ASSERT_FALSE(focused.empty());
    tests::CompareBitmapToBitmap(focused, original, "instance_retains_color",
                                 tests::PixelmatchIdentityParams());
  }
  const auto otherBefore = crop(before, 138.0);
  const auto otherInFocus = crop(isolated, 138.0);
  ASSERT_FALSE(otherBefore.empty());
  ASSERT_FALSE(otherInFocus.empty());
  EXPECT_GT(otherInFocus.pixels[2], otherBefore.pixels[2]);
  auto params = tests::PixelmatchIdentityParams();
  params.maxMismatchedPixels = std::numeric_limits<int>::max();
  int changed = 0;
  tests::CompareBitmapToBitmap(otherInFocus, otherBefore, "other_artwork_dimmed", params, &changed);
  EXPECT_GT(changed, 0);
  // INVARIANT: Select after the double-click interval so the second click does not enter text
  // editing.
  const auto sourceRect = app.document().document().querySelector("defs rect");
  ASSERT_THAT(sourceRect, testing::Ne(std::nullopt));
  gui::EditorWindowInputOverride pause{
      .deltaSeconds = ImGui::GetIO().MouseDoubleClickTime + 1.0 / 60.0,
      .mousePosition = viewport.documentToScreen(Vector2d(52, 110))};
  ExpectPresentationSlot(window);
  window.beginFrameWithInput(pause);
  shell.runFrame();
  window.endFrame();
  click(Vector2d(52, 110));
  for (const tests::HangGuard guard; app.selectedElement() != sourceRect && guard.active();) {
    pointerFrame(Vector2d(52, 110), false);
  }
  ASSERT_THAT(app.selectedElement(), testing::Optional(*sourceRect));
  EXPECT_NE(EditorShellTestAccess::Coordinator(shell).framePresentation(), nullptr);
  const auto selected = CaptureShellFrame(window, shell, /*contentOnly=*/false);
  tests::CompareBitmapToBitmap(crop(selected, 48.0), crop(before, 48.0),
                               "selected_instance_retains_color",
                               tests::PixelmatchIdentityParams());

  click(Vector2d(145, 112));
  click(Vector2d(145, 112));
  for (const tests::HangGuard guard; app.focusedUse() && guard.active();) {
    pointerFrame(Vector2d(145, 112), false);
  }
  EXPECT_THAT(app.editingScope(), testing::Eq(std::nullopt));
  EXPECT_THAT(app.selectedElement(), testing::Optional(*first));

  if (const char* outputDir = std::getenv("TEST_UNDECLARED_OUTPUTS_DIR")) {
    const auto path = std::filesystem::path(outputDir) / "shared-definition-focus.png";
    (void)svg::RendererImageIO::writeRgbaPixelsToPngFile(
        path.string().c_str(), isolated.pixels, isolated.dimensions.x, isolated.dimensions.y,
        isolated.rowBytes / 4u);
  }
}

TEST(EditorShellTest, GroupIsolationCutoutFollowsEachPresentedDragPose) {
  gui::EditorWindow window(TestWindowOptions({
      .title = "Group isolation moving cutout",
      .initialWidth = 960,
      .initialHeight = 720,
      .forceOffscreenRenderTarget = true,
      .enableFramebufferReadback = true,
  }));
  if (!window.valid()) {
    GTEST_SKIP() << "Framebuffer readback is unavailable on this host";
  }
  constexpr std::string_view source = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="320" height="200">
      <g id="focus"><rect id="moving" x="80" y="90" width="32" height="36" fill="#c57326"/>
        <rect x="175" y="90" width="30" height="36" fill="#c57326"/></g>
      <rect x="250" y="90" width="30" height="36" fill="#c57326"/>
    </svg>)svg";
  EditorShell shell(window, OptionsWithSource(source));
  auto& app = EditorShellTestAccess::App(shell);
  const auto group = app.document().document().querySelector("#focus");
  const auto moving = app.document().document().querySelector("#moving");
  ASSERT_THAT(group, testing::Ne(std::nullopt));
  ASSERT_THAT(moving, testing::Ne(std::nullopt));
  ASSERT_TRUE(app.enterGroupEdit(*group));
  app.setSelection(*moving);

  auto& coordinator = EditorShellTestAccess::Coordinator(shell);
  const auto layerReady = [&] {
    const auto frame = coordinator.framePresentation();
    return frame && !frame->selectionBounds().empty() &&
           std::ranges::any_of(frame->tiles(), [&](const auto& tile) {
             return tile.layerEntity == moving->entity();
           });
  };
  for (const tests::HangGuard guard; !layerReady() && guard.active();) {
    RunShellFrame(window, shell);
  }
  ASSERT_TRUE(layerReady());

  const auto viewport = shell.viewportForReadback();
  const auto crop = [&](const svg::RendererBitmap& bitmap, double x) {
    return CropDocumentRect(bitmap, viewport, window.displayScale(), Box2d::FromXYWH(x, 115, 5, 5));
  };
  const auto groupFocus = CaptureShellFrame(window, shell);
  const auto baseline = crop(groupFocus, 93);
  if (const char* outputDir = std::getenv("TEST_UNDECLARED_OUTPUTS_DIR")) {
    const auto path = std::filesystem::path(outputDir) / "group-focus.png";
    (void)svg::RendererImageIO::writeRgbaPixelsToPngFile(
        path.string().c_str(), groupFocus.pixels, groupFocus.dimensions.x, groupFocus.dimensions.y,
        groupFocus.rowBytes / 4u);
  }
  ASSERT_FALSE(baseline.empty());

  const auto dragFrame = [&](double mouseX, bool readPixels) {
    gui::EditorWindowInputOverride input{.mousePosition =
                                             viewport.documentToScreen(Vector2d(mouseX, 108))};
    input.mouseDown[0] = true;
    ExpectPresentationSlot(window);
    window.beginFrameWithInput(input);
    shell.runFrame();
    if (readPixels) {
      return window.endFrameAndReadPixels();
    }
    window.endFrame();
    return svg::RendererBitmap{};
  };

  dragFrame(96, /*readPixels=*/false);
  for (const tests::HangGuard guard;
       !EditorShellTestAccess::SelectToolIsDragging(shell) && guard.active();) {
    dragFrame(96, /*readPixels=*/false);
  }
  ASSERT_TRUE(EditorShellTestAccess::SelectToolIsDragging(shell));

  // INVARIANT: Hold back the new raster so only retained pixels can follow the pointer.
  shell.renderWorkerForReplay().setWithholdCompositorTilesForTesting(true);
  for (double translation : {-25.0, -30.0, -35.0, -40.0}) {
    SCOPED_TRACE(translation);
    const auto pixels = dragFrame(96 + translation, /*readPixels=*/true);
    const auto frame = coordinator.framePresentation();
    ASSERT_NE(frame, nullptr);
    EXPECT_TRUE(frame->followsPointer());
    ASSERT_THAT(frame->selectionBounds(), testing::SizeIs(1));
    EXPECT_NEAR(frame->selectionBounds().front().topLeft.x, 80 + translation, 0.01);
    const auto moved = crop(pixels, 93 + translation);
    ASSERT_FALSE(moved.empty());
    tests::CompareBitmapToBitmap(moved, baseline, "dragged_shape_inside_focus_cutout",
                                 tests::PixelmatchIdentityParams());
  }
  shell.renderWorkerForReplay().setWithholdCompositorTilesForTesting(false);
}

TEST(EditorShellTest, PartlyOffscreenSplashShineEllipseFirstHeldMoveMatchesSettledPixels) {
  gui::EditorWindow window(TestWindowOptions({
      .title = "Partly offscreen splash drag pixels",
      .initialWidth = 960,
      .initialHeight = 720,
      .forceOffscreenRenderTarget = true,
      .enableFramebufferReadback = true,
  }));
  if (!window.valid()) {
    GTEST_SKIP() << "Framebuffer readback is unavailable on this host";
  }
  ExpectTestWindowScale(window, Vector2i(960, 720), kTestContentScale);
  const EditorSample* splash = FindEditorSample("donner-splash");
  ASSERT_NE(splash, nullptr);
  EditorShell shell(window, OptionsWithSource(splash->source, "donner_splash.svg"));
  ASSERT_TRUE(shell.valid());
  DriveGlobalShortcut(shell, {ImGuiKey_A});
  EditorApp& app = EditorShellTestAccess::App(shell);
  // INVARIANT: This canvas hit must select the child ellipse. Explicit group promotion is a
  // separate contract covered by the compositor test for #Background_shine.
  const auto shine = app.document().document().querySelector("#Background_shine ellipse");
  ASSERT_THAT(shine, testing::Optional(testing::_));
  const Entity shineEntity = shine->entity();
  const std::optional<Box2d> originalWorldBounds =
      shine->cast<svg::SVGGeometryElement>().worldBounds();
  ASSERT_TRUE(originalWorldBounds.has_value());

  const auto captureFrame = [&](bool contentOnly = false) {
    return CaptureShellFrame(window, shell, contentOnly);
  };
  const auto settleFrame = [&](std::string_view stage, std::uint64_t minimumVersion,
                               bool requireSelectedCache = false,
                               bool requireRequestedDensity = true) {
    const tests::HangGuard guard;
    for (int frame = 0; guard.active(); ++frame) {
      window.beginFrame();
      shell.runFrame();
      window.endFrame();
      if (!shell.renderWorkerForReplay().waitUntilNoRenderInFlightForTesting(guard.deadline())) {
        ADD_FAILURE() << "The splash render did not complete within the hang guard at " << stage
                      << " frame=" << frame
                      << " rendererBusy=" << shell.renderWorkerForReplay().isBusy()
                      << " renderInFlight="
                      << shell.renderWorkerForReplay().hasRenderInFlightForTesting()
                      << " heldResultPolls="
                      << shell.renderWorkerForReplay().replayResultHoldPollCountForTesting();
        return false;
      }
      if (requireSelectedCache && frame == 0) {
        // INVARIANT: Settle the viewport before requiring prewarm. Otherwise a debounce still
        // blocks it.
        RenderCoordinator& coordinator = EditorShellTestAccess::Coordinator(shell);
        RenderCoordinatorTestAccess::makeCanvasCommitDue(coordinator);
        RenderCoordinatorTestAccess::makeRasterViewportSettled(coordinator);
        continue;
      }
      if (!app.document().hasPendingMutations() && !shell.renderWorkerForReplay().isBusy() &&
          app.document().currentFrameVersion() >= minimumVersion &&
          EditorShellTestAccess::DisplayedDocVersion(shell) ==
              app.document().currentFrameVersion() &&
          CachedRasterCoversVisibleArtboard(shell, shell.viewportForReadback(),
                                            requireRequestedDensity) &&
          (!requireSelectedCache || EditorShellTestAccess::Coordinator(shell)
                                        .compositedPresentation()
                                        .hasCachedTexturesForEntity(shineEntity))) {
        return true;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    const LayerInspectorStatusReadback status = shell.layerInspectorStatusForReadback();
    const auto frame = EditorShellTestAccess::Coordinator(shell).framePresentation();
    ADD_FAILURE() << "The splash did not produce a stable cached frame at " << stage
                  << ": minimumVersion=" << minimumVersion
                  << " current=" << app.document().currentFrameVersion()
                  << " displayed=" << EditorShellTestAccess::DisplayedDocVersion(shell)
                  << " tiles=" << status.tiles.size()
                  << " rendererBusy=" << EditorShellTestAccess::RendererBusy(shell)
                  << " pendingMutations=" << app.document().hasPendingMutations()
                  << " renderInFlight="
                  << shell.renderWorkerForReplay().hasRenderInFlightForTesting()
                  << " heldResultPolls="
                  << shell.renderWorkerForReplay().replayResultHoldPollCountForTesting()
                  << " requireRequestedDensity=" << requireRequestedDensity
                  << " presentedRect=" << (frame != nullptr ? frame->rasterDocumentRect() : Box2d())
                  << " presentedPixels="
                  << (frame != nullptr ? frame->rasterOutputSizePx() : Vector2i::Zero())
                  << " presentedOverview=" << (frame != nullptr && frame->usesOverviewRaster())
                  << " requestedRect=" << shell.viewportForReadback().rasterViewport().documentRect
                  << " requestedPixels="
                  << shell.viewportForReadback().rasterViewport().outputSizePx;
    return false;
  };
  ASSERT_TRUE(settleFrame("initial", app.document().currentFrameVersion()));
  // INVARIANT: Use Actual Size so part of this sample remains offscreen; its initial fit hides
  // the conditions needed for the clipped-tile regression.
  MenuBarActions actualSize;
  actualSize.actualSize = true;
  EditorShellTestAccess::ApplyMenuActions(shell, actualSize);
  ASSERT_DOUBLE_EQ(shell.viewportForReadback().zoom, 1.0);
  ASSERT_TRUE(settleFrame("actual size", app.document().currentFrameVersion()));
  app.setSelection(*shine);
  ASSERT_THAT(settleFrame("selected", app.document().currentFrameVersion(),
                          /*requireSelectedCache=*/true),
              testing::Eq(true));

  const ViewportState viewport = shell.viewportForReadback();
  const EditorRasterViewport visibleRaster = viewport.rasterViewport();
  ASSERT_TRUE(visibleRaster.viewportBounded);
  ASSERT_NE(visibleRaster.outputSizePx, viewport.selectedPrewarmRasterViewport().outputSizePx)
      << "The regression needs a small pane whose selected prewarm would change tile dimensions";
  EXPECT_THAT(CachedRasterCoversVisibleArtboard(shell, viewport, /*requireRequestedDensity=*/true),
              testing::Eq(true))
      << "Selecting the ellipse must retain complete visible coverage at the requested density; "
      << RenderCoordinatorTestAccess::overviewScheduleState(
             EditorShellTestAccess::Coordinator(shell), app, shell.viewportForReadback());
  const std::optional<Box2d> originalChromeBounds =
      EditorShellTestAccess::SelectionChromeFirstBoundsDoc(shell);
  ASSERT_TRUE(originalChromeBounds.has_value());
  const svg::RendererBitmap beforeMove = captureFrame(/*contentOnly=*/true);
  ASSERT_FALSE(beforeMove.empty());

  // INVARIANT: Move the ellipse far enough to expose initially off-artboard rows. Hold the
  // worker result so a fresh raster cannot conceal a clipped retained tile.
  EditorShellTestAccess::HoldRenderResultsForPolls(shell, 12);
  shell.queueDocumentSpaceReplayInputForTesting(EditorShellDocumentReplayInput{
      .documentPoint = Vector2d(300.0, 80.0),
      .leftMouseDown = true,
      .leftMousePressed = true,
  });
  (void)captureFrame();
  ASSERT_THAT(app.selectedElement(), testing::Optional(testing::_));
  ASSERT_EQ(app.selectedElement()->entity(), shineEntity);
  shell.queueDocumentSpaceReplayInputForTesting(EditorShellDocumentReplayInput{
      .documentPoint = Vector2d(300.0, 380.0),
      .leftMouseDown = true,
  });
  (void)captureFrame();
  ASSERT_THAT(app.selectedElement(), testing::Optional(testing::_));
  ASSERT_EQ(app.selectedElement()->entity(), shineEntity);
  const LayerInspectorStatusReadback firstStatus = shell.layerInspectorStatusForReadback();
  ASSERT_THAT(firstStatus.activeDragPreview, testing::Optional(testing::_));
  EXPECT_NEAR(firstStatus.activeDragPreview->translation.y, 300.0, 1e-6);
  EXPECT_GT(EditorShellTestAccess::SelectionChromePathCount(shell), 0u)
      << "The first moved pixels must keep the selection outline aligned with the live shape";
  const std::optional<Box2d> firstChromeBounds =
      EditorShellTestAccess::SelectionChromeFirstBoundsDoc(shell);
  ASSERT_TRUE(firstChromeBounds.has_value());
  EXPECT_NEAR(firstChromeBounds->topLeft.x, originalChromeBounds->topLeft.x, 1e-6);
  EXPECT_NEAR(firstChromeBounds->bottomRight.x, originalChromeBounds->bottomRight.x, 1e-6);
  EXPECT_NEAR(firstChromeBounds->topLeft.y - originalChromeBounds->topLeft.y, 300.0, 1e-6);
  EXPECT_NEAR(firstChromeBounds->bottomRight.y - originalChromeBounds->bottomRight.y, 300.0, 1e-6);
  const svg::RendererBitmap firstMove = captureFrame(/*contentOnly=*/true);
  ASSERT_THAT(firstMove.empty(), testing::IsFalse());

  shell.renderWorkerForReplay().releaseReplayResultHoldForTesting();
  const std::uint64_t heldDragVersion = app.document().currentFrameVersion();
  shell.queueDocumentSpaceReplayInputForTesting(EditorShellDocumentReplayInput{
      .documentPoint = Vector2d(300.0, 380.0),
      .leftMouseReleased = true,
  });
  (void)captureFrame();
  ASSERT_THAT(settleFrame("released", heldDragVersion, /*requireSelectedCache=*/false,
                          /*requireRequestedDensity=*/false),
              testing::Eq(true));
  const std::optional<svg::SVGElement> movedShine =
      app.document().document().querySelector("#Background_shine ellipse");
  ASSERT_TRUE(movedShine.has_value());
  const std::optional<Box2d> movedWorldBounds =
      movedShine->cast<svg::SVGGeometryElement>().worldBounds();
  ASSERT_TRUE(movedWorldBounds.has_value());
  EXPECT_NEAR(movedWorldBounds->topLeft.x, originalWorldBounds->topLeft.x, 1e-6);
  EXPECT_NEAR(movedWorldBounds->bottomRight.x, originalWorldBounds->bottomRight.x, 1e-6);
  EXPECT_NEAR(movedWorldBounds->topLeft.y - originalWorldBounds->topLeft.y, 300.0, 1e-6)
      << " pendingMutations=" << app.document().hasPendingMutations()
      << " rendererBusy=" << shell.renderWorkerForReplay().isBusy()
      << " renderInFlight=" << shell.renderWorkerForReplay().hasRenderInFlightForTesting()
      << " heldResultPolls=" << shell.renderWorkerForReplay().replayResultHoldPollCountForTesting();
  EXPECT_NEAR(movedWorldBounds->bottomRight.y - originalWorldBounds->bottomRight.y, 300.0, 1e-6);
  const svg::RendererBitmap settled = captureFrame(/*contentOnly=*/true);
  ASSERT_EQ(beforeMove.dimensions, firstMove.dimensions);
  ASSERT_EQ(firstMove.dimensions, settled.dimensions);

  const auto cropDocumentRect = [&](const svg::RendererBitmap& bitmap, const Box2d& documentRect) {
    return CropDocumentRect(bitmap, viewport, window.displayScale(), documentRect);
  };
  // INVARIANT: Compare a sky crop containing the pixels the drag removes. The changed signal
  // must be present before comparing the held frame to its settled composition.
  const Box2d upperSky = Box2d::FromXYWH(270.0, 40.0, 70.0, 50.0);
  const svg::RendererBitmap beforeSky = cropDocumentRect(beforeMove, upperSky);
  const svg::RendererBitmap firstSky = cropDocumentRect(firstMove, upperSky);
  const svg::RendererBitmap settledSky = cropDocumentRect(settled, upperSky);
  ASSERT_FALSE(beforeSky.empty());
  ASSERT_FALSE(firstSky.empty());
  ASSERT_FALSE(settledSky.empty());
  tests::BitmapGoldenCompareParams signalParams = tests::PixelmatchIdentityParams();
  signalParams.maxMismatchedPixels = std::numeric_limits<int>::max();
  int movedSkyPixels = -1;
  tests::CompareBitmapToBitmap(beforeSky, settledSky, "shine_upper_sky_changed", signalParams,
                               &movedSkyPixels);
  EXPECT_GT(movedSkyPixels, 25) << "The moved shine must visibly change the upper-sky crop";
  // INVARIANT: Bound edge-antialiasing variation below the changed-sky signal so the comparison
  // still catches a missing drag tile.
  tests::CompareBitmapToBitmap(firstSky, settledSky, "shine_first_held_frame_matches_settled",
                               tests::ApprovedPixelToleranceParams(0.02f, 100));
  if (const char* outputDir = std::getenv("TEST_UNDECLARED_OUTPUTS_DIR")) {
    const std::array<std::pair<const char*, const svg::RendererBitmap*>, 3> screenshots = {
        std::pair{"before.png", &beforeMove}, std::pair{"first.png", &firstMove},
        std::pair{"settled.png", &settled}};
    for (const auto& [name, bitmap] : screenshots) {
      const std::filesystem::path path = std::filesystem::path(outputDir) / name;
      (void)svg::RendererImageIO::writeRgbaPixelsToPngFile(
          path.string().c_str(), bitmap->pixels, bitmap->dimensions.x, bitmap->dimensions.y,
          bitmap->rowBytes / 4u);
    }
  }
  // INVARIANT: Full-object cache tiles can exceed the artboard; composition must retain root
  // clipping so the crop outside the artboard remains checkerboard.
  const Box2d belowArtboard = Box2d::FromXYWH(460.0, 535.0, 10.0, 10.0);
  const svg::RendererBitmap beforeOutside = cropDocumentRect(beforeMove, belowArtboard);
  const svg::RendererBitmap firstOutside = cropDocumentRect(firstMove, belowArtboard);
  ASSERT_FALSE(beforeOutside.empty()) << "The viewport must expose a point below the SVG root";
  ASSERT_FALSE(firstOutside.empty());
  tests::CompareBitmapToBitmap(firstOutside, beforeOutside, "shine_artboard_clip",
                               tests::PixelmatchIdentityParams());
}

TEST(EditorShellTest, ColdSplashShineDragGetsFullTileBeforeMouseUp) {
  gui::EditorWindow window(TestWindowOptions({
      .title = "Cold splash shine drag pixels",
      .initialWidth = 960,
      .initialHeight = 720,
      .forceOffscreenRenderTarget = true,
      .enableFramebufferReadback = true,
  }));
  if (!window.valid()) {
    GTEST_SKIP() << "Framebuffer readback is unavailable on this host";
  }
  ExpectTestWindowScale(window, Vector2i(960, 720), kTestContentScale);
  const EditorSample* splash = FindEditorSample("donner-splash");
  ASSERT_NE(splash, nullptr);
  EditorShell shell(window, OptionsWithSource(splash->source, "donner_splash.svg"));
  ASSERT_TRUE(shell.valid());
  DriveGlobalShortcut(shell, {ImGuiKey_A});
  EditorApp& app = EditorShellTestAccess::App(shell);
  const auto shine = app.document().document().querySelector("#Background_shine ellipse");
  ASSERT_TRUE(shine.has_value());
  const Entity shineEntity = shine->entity();
  const auto captureContent = [&] {
    return CaptureShellFrame(window, shell, /*contentOnly=*/true);
  };
  const auto waitForCurrentFrame = [&](bool requireRequestedDensity = false) {
    const tests::HangGuard guard;
    for (int frame = 0; guard.active(); ++frame) {
      (void)captureContent();
      if (!shell.renderWorkerForReplay().waitUntilNoRenderInFlightForTesting(guard.deadline())) {
        ADD_FAILURE() << "Cold shine render did not complete within the hang guard at frame "
                      << frame << " rendererBusy=" << shell.renderWorkerForReplay().isBusy()
                      << " renderInFlight="
                      << shell.renderWorkerForReplay().hasRenderInFlightForTesting()
                      << " heldResultPolls="
                      << shell.renderWorkerForReplay().replayResultHoldPollCountForTesting();
        return false;
      }
      const LayerInspectorStatusReadback status = shell.layerInspectorStatusForReadback();
      const bool dragTileReady =
          !status.activeDragPreview.has_value() ||
          std::ranges::any_of(status.tiles, [](const LayerInspectorStatusReadback::Tile& tile) {
            return tile.isDragTarget;
          });
      if (!app.document().hasPendingMutations() && !shell.renderWorkerForReplay().isBusy() &&
          EditorShellTestAccess::DisplayedDocVersion(shell) ==
              app.document().currentFrameVersion() &&
          CachedRasterCoversVisibleArtboard(shell, shell.viewportForReadback(),
                                            requireRequestedDensity) &&
          dragTileReady) {
        return true;
      }
    }
    const LayerInspectorStatusReadback status = shell.layerInspectorStatusForReadback();
    const auto frame = EditorShellTestAccess::Coordinator(shell).framePresentation();
    ADD_FAILURE()
        << "Cold shine frame did not reach its held-pointer cache: "
        << RenderCoordinatorTestAccess::overviewScheduleState(
               EditorShellTestAccess::Coordinator(shell), app, shell.viewportForReadback())
        << " pendingMutations=" << app.document().hasPendingMutations()
        << " dragging=" << status.selectionDragging
        << " activePreview=" << status.activeDragPreview.has_value()
        << " tiles=" << status.tiles.size() << " dragTiles="
        << std::ranges::count_if(
               status.tiles,
               [](const LayerInspectorStatusReadback::Tile& tile) { return tile.isDragTarget; })
        << " renderInFlight=" << shell.renderWorkerForReplay().hasRenderInFlightForTesting()
        << " heldResultPolls="
        << shell.renderWorkerForReplay().replayResultHoldPollCountForTesting()
        << " requireRequestedDensity=" << requireRequestedDensity
        << " presentedRect=" << (frame != nullptr ? frame->rasterDocumentRect() : Box2d())
        << " presentedPixels="
        << (frame != nullptr ? frame->rasterOutputSizePx() : Vector2i::Zero())
        << " presentedOverview=" << (frame != nullptr && frame->usesOverviewRaster())
        << " requestedRect=" << shell.viewportForReadback().rasterViewport().documentRect
        << " requestedPixels=" << shell.viewportForReadback().rasterViewport().outputSizePx;
    return false;
  };
  ASSERT_THAT(waitForCurrentFrame(/*requireRequestedDensity=*/true), testing::Eq(true));
  const ViewportState viewport = shell.viewportForReadback();
  const svg::RendererBitmap before = captureContent();

  // INVARIANT: Send mouse-down and movement without prewarm or mouse-up so capture starts cold.
  shell.queueDocumentSpaceReplayInputForTesting(EditorShellDocumentReplayInput{
      .documentPoint = Vector2d(300.0, 80.0),
      .leftMouseDown = true,
      .leftMousePressed = true,
  });
  (void)captureContent();
  ASSERT_TRUE(app.selectedElement().has_value());
  ASSERT_EQ(app.selectedElement()->entity(), shineEntity);
  shell.queueDocumentSpaceReplayInputForTesting(EditorShellDocumentReplayInput{
      .documentPoint = Vector2d(300.0, 380.0),
      .leftMouseDown = true,
  });
  (void)captureContent();
  ASSERT_TRUE(waitForCurrentFrame()) << "The selected tile must arrive while the pointer is held";
  const svg::RendererBitmap held = captureContent();
  const LayerInspectorStatusReadback heldStatus = shell.layerInspectorStatusForReadback();
  ASSERT_TRUE(heldStatus.activeDragPreview.has_value());
  EXPECT_NEAR(heldStatus.activeDragPreview->translation.y, 300.0, 1e-6);
  const bool hasFullShineTile =
      std::ranges::any_of(heldStatus.tiles, [](const LayerInspectorStatusReadback::Tile& tile) {
        // INVARIANT: A cold capture can see the translated bounds. Verify the full ellipse
        // dimensions rather than requiring its pre-drag origin.
        return tile.isDragTarget && tile.bitmapDimsDoc.x > 400.0 && tile.bitmapDimsDoc.y > 500.0;
      });
  EXPECT_TRUE(hasFullShineTile)
      << "The first cold drag capture must retain source pixels above the artboard";

  shell.queueDocumentSpaceReplayInputForTesting(EditorShellDocumentReplayInput{
      .documentPoint = Vector2d(300.0, 380.0),
      .leftMouseReleased = true,
  });
  (void)captureContent();
  ASSERT_TRUE(waitForCurrentFrame());
  const svg::RendererBitmap settled = captureContent();
  const Box2d sky = Box2d::FromXYWH(270.0, 40.0, 70.0, 50.0);
  const svg::RendererBitmap beforeSky =
      CropDocumentRect(before, viewport, window.displayScale(), sky);
  const svg::RendererBitmap heldSky = CropDocumentRect(held, viewport, window.displayScale(), sky);
  const svg::RendererBitmap settledSky =
      CropDocumentRect(settled, viewport, window.displayScale(), sky);
  ASSERT_FALSE(beforeSky.empty());
  ASSERT_FALSE(heldSky.empty());
  ASSERT_FALSE(settledSky.empty());
  tests::BitmapGoldenCompareParams signalParams = tests::PixelmatchIdentityParams();
  signalParams.maxMismatchedPixels = std::numeric_limits<int>::max();
  int changedPixels = -1;
  tests::CompareBitmapToBitmap(heldSky, beforeSky, "cold_shine_held_pixel_change", signalParams,
                               &changedPixels);
  EXPECT_GT(changedPixels, 0);
  tests::CompareBitmapToBitmap(heldSky, settledSky, "cold_shine_held_matches_settled",
                               tests::ApprovedPixelToleranceParams(0.02f, 100));
}

TEST(EditorShellTest, GeodeMaskedChildrenUpdateCanvasThroughTwoHeldMoves) {
  gui::EditorWindow window(TestWindowOptions({
      .title = "Geode masked child held drag pixels",
      .initialWidth = 1024,
      .initialHeight = 768,
      .forceOffscreenRenderTarget = true,
      .enableFramebufferReadback = true,
  }));
  if (!window.valid()) {
    GTEST_SKIP() << "Framebuffer readback is unavailable on this host";
  }
  const EditorSample* splash = FindEditorSample("geode-splash");
  ASSERT_NE(splash, nullptr);
  EditorShell shell(window, OptionsWithSource(splash->source, "geode_splash.svg"));
  ASSERT_TRUE(shell.valid());
  DriveGlobalShortcut(shell, {ImGuiKey_A});
  EditorApp& app = EditorShellTestAccess::App(shell);
  const auto captureContent = [&] {
    return CaptureShellFrame(window, shell, /*contentOnly=*/true);
  };
  const auto awaitPresentation = [&] {
    for (const tests::HangGuard guard; guard.active();) {
      (void)captureContent();
      if (!shell.renderWorkerForReplay().waitUntilNoRenderInFlightForTesting(guard.deadline())) {
        break;
      }
      if (!app.document().hasPendingMutations() &&
          EditorShellTestAccess::DisplayedDocVersion(shell) ==
              app.document().currentFrameVersion()) {
        return;
      }
    }
    FAIL() << "Geode drag frame did not reach the presenter while the pointer was held: current="
           << app.document().currentFrameVersion()
           << " displayed=" << EditorShellTestAccess::DisplayedDocVersion(shell)
           << " rendererBusy=" << EditorShellTestAccess::RendererBusy(shell);
  };
  awaitPresentation();

  for (const char* id : {"central-crown-face-2", "central-silhouette"}) {
    SCOPED_TRACE(id);
    const std::optional<svg::SVGElement> target =
        app.document().document().querySelector(std::string("#") + id);
    ASSERT_TRUE(target.has_value());
    const std::optional<Box2d> bounds = target->cast<svg::SVGGeometryElement>().worldBounds();
    ASSERT_TRUE(bounds.has_value());
    app.setSelection(*target);
    EditorShellTestAccess::SetRequestRenderAtEndOfFrame(shell);
    (void)captureContent();
    awaitPresentation();

    const ViewportState viewport = shell.viewportForReadback();
    const Vector2d start = (bounds->topLeft + bounds->bottomRight) / 2.0;
    const Box2d contentCrop = Box2d::FromXYWH(bounds->topLeft.x - 8.0, bounds->topLeft.y - 8.0,
                                              bounds->width() + 116.0, bounds->height() + 16.0);
    const svg::RendererBitmap before = captureContent();
    ASSERT_TRUE(EditorShellTestAccess::BeginSelectedShapeDrag(shell, start, *bounds));
    (void)EditorShellTestAccess::MoveSelectedShapeDrag(shell, start + Vector2d(10.0, 0.0));
    awaitPresentation();
    const svg::RendererBitmap firstHeld = captureContent();
    const LayerInspectorStatusReadback firstStatus = shell.layerInspectorStatusForReadback();
    ASSERT_TRUE(firstStatus.activeDragPreview.has_value());
    EXPECT_NEAR(firstStatus.activeDragPreview->translation.x, 10.0, 1e-6);
    const std::optional<Box2d> firstBounds = target->cast<svg::SVGGeometryElement>().worldBounds();
    ASSERT_TRUE(firstBounds.has_value());
    EXPECT_NEAR(firstBounds->topLeft.x - bounds->topLeft.x, 10.0, 1e-6);
    (void)EditorShellTestAccess::MoveSelectedShapeDrag(shell, start + Vector2d(20.0, 0.0));
    awaitPresentation();
    const svg::RendererBitmap secondHeld = captureContent();
    const LayerInspectorStatusReadback secondStatus = shell.layerInspectorStatusForReadback();
    ASSERT_TRUE(secondStatus.activeDragPreview.has_value());
    EXPECT_NEAR(secondStatus.activeDragPreview->translation.x, 20.0, 1e-6);
    const std::optional<Box2d> secondBounds = target->cast<svg::SVGGeometryElement>().worldBounds();
    ASSERT_TRUE(secondBounds.has_value());
    EXPECT_NEAR(secondBounds->topLeft.x - bounds->topLeft.x, 20.0, 1e-6);

    const svg::RendererBitmap beforeCrop =
        CropDocumentRect(before, viewport, window.displayScale(), contentCrop);
    const svg::RendererBitmap firstCrop =
        CropDocumentRect(firstHeld, viewport, window.displayScale(), contentCrop);
    const svg::RendererBitmap secondCrop =
        CropDocumentRect(secondHeld, viewport, window.displayScale(), contentCrop);
    ASSERT_FALSE(beforeCrop.empty());
    ASSERT_FALSE(firstCrop.empty());
    ASSERT_FALSE(secondCrop.empty());
    tests::BitmapGoldenCompareParams signalParams = tests::PixelmatchIdentityParams();
    signalParams.maxMismatchedPixels = std::numeric_limits<int>::max();
    int firstMovePixels = -1;
    int secondMovePixels = -1;
    tests::CompareBitmapToBitmap(firstCrop, beforeCrop, std::string(id) + "_first_held_move",
                                 signalParams, &firstMovePixels);
    tests::CompareBitmapToBitmap(secondCrop, firstCrop, std::string(id) + "_second_held_move",
                                 signalParams, &secondMovePixels);
    if (firstMovePixels == 0 || secondMovePixels == 0) {
      if (const char* outputDir = std::getenv("TEST_UNDECLARED_OUTPUTS_DIR")) {
        const std::array<std::pair<const char*, const svg::RendererBitmap*>, 3> frames = {
            std::pair{"before", &beforeCrop}, std::pair{"first", &firstCrop},
            std::pair{"second", &secondCrop}};
        for (const auto& [stage, bitmap] : frames) {
          const std::filesystem::path path =
              std::filesystem::path(outputDir) / (std::string(id) + "_" + stage + ".png");
          (void)svg::RendererImageIO::writeRgbaPixelsToPngFile(
              path.string().c_str(), bitmap->pixels, bitmap->dimensions.x, bitmap->dimensions.y,
              bitmap->rowBytes / 4u);
        }
      }
    }
    EXPECT_GT(firstMovePixels, 0)
        << "The canvas stayed frozen through the first held move: current="
        << firstStatus.documentFrameVersion << " displayed=" << firstStatus.displayedDocVersion
        << " tiles=" << firstStatus.tiles.size();
    EXPECT_GT(secondMovePixels, 0)
        << "The canvas stayed frozen through the next held move: current="
        << secondStatus.documentFrameVersion << " displayed=" << secondStatus.displayedDocVersion
        << " tiles=" << secondStatus.tiles.size();

    EditorShellTestAccess::EndSelectedShapeDrag(shell, start + Vector2d(20.0, 0.0));
    EditorShellTestAccess::SetRequestRenderAtEndOfFrame(shell);
    (void)captureContent();
    awaitPresentation();
  }
}

// The Geode crown face sits under a clip, so the compositor keeps it in owning tiles and can give
// it no layer of its own. Once a held move is presented, holding the pointer still must let the
// render worker go idle. Asking for the refused layer again re-rendered the same document every
// frame, so the newest presented frame never settled while the mouse stayed down.
TEST(EditorShellTest, GeodeCrownHeldStillStopsRenderingOnceItsMoveIsPresented) {
  gui::EditorWindow window(TestWindowOptions({
      .title = "Geode crown held still",
      .initialWidth = 1024,
      .initialHeight = 768,
      .forceOffscreenRenderTarget = true,
      .enableFramebufferReadback = true,
  }));
  if (!window.valid()) {
    GTEST_SKIP() << "Framebuffer readback is unavailable on this host";
  }
  const EditorSample* splash = FindEditorSample("geode-splash");
  ASSERT_NE(splash, nullptr);
  EditorShell shell(window, OptionsWithSource(splash->source, "geode_splash.svg"));
  ASSERT_TRUE(shell.valid());
  DriveGlobalShortcut(shell, {ImGuiKey_A});
  EditorApp& app = EditorShellTestAccess::App(shell);
  const auto runFrame = [&] { (void)CaptureShellFrame(window, shell, /*contentOnly=*/true); };
  const auto awaitPresentation = [&] {
    for (const tests::HangGuard guard; guard.active();) {
      runFrame();
      if (!shell.renderWorkerForReplay().waitUntilNoRenderInFlightForTesting(guard.deadline())) {
        break;
      }
      if (!app.document().hasPendingMutations() &&
          EditorShellTestAccess::DisplayedDocVersion(shell) ==
              app.document().currentFrameVersion()) {
        return;
      }
    }
    FAIL() << "The crown frame did not reach the presenter: current="
           << app.document().currentFrameVersion()
           << " displayed=" << EditorShellTestAccess::DisplayedDocVersion(shell)
           << " rendererBusy=" << EditorShellTestAccess::RendererBusy(shell);
  };
  awaitPresentation();

  const std::optional<svg::SVGElement> crown =
      app.document().document().querySelector("#central-crown-face-2");
  ASSERT_TRUE(crown.has_value());
  const std::optional<Box2d> bounds = crown->cast<svg::SVGGeometryElement>().worldBounds();
  ASSERT_TRUE(bounds.has_value());
  app.setSelection(*crown);
  EditorShellTestAccess::SetRequestRenderAtEndOfFrame(shell);
  runFrame();
  awaitPresentation();

  const Vector2d start = (bounds->topLeft + bounds->bottomRight) / 2.0;
  ASSERT_TRUE(EditorShellTestAccess::BeginSelectedShapeDrag(shell, start, *bounds));
  for (const double dx : {12.0, 24.0}) {
    SCOPED_TRACE(dx);
    (void)EditorShellTestAccess::MoveSelectedShapeDrag(shell, start + Vector2d(dx, 0.0));
    awaitPresentation();
    const LayerInspectorStatusReadback moved = shell.layerInspectorStatusForReadback();
    ASSERT_TRUE(moved.activeDragPreview.has_value()) << "the drag must still be held";
    ASSERT_EQ(moved.activeDragPreview->entity, crown->entity());
    ASSERT_NEAR(moved.activeDragPreview->translation.x, dx, 1e-6);

    // The presented frame may still lag the pose by the one render that represents it. After that
    // the held, unmoving drag has nothing new to draw.
    std::ostringstream posts;
    const auto stillFrame = [&](int frame) {
      runFrame();
      const int posted = EditorShellTestAccess::RenderRequestsPosted(shell);
      if (posted > 0) {
        const std::optional<RenderAttemptIdentity> attempt =
            EditorShellTestAccess::LastPostedAttempt(shell);
        posts << "\n  frame=" << frame << " posted=" << posted
              << " version=" << (attempt.has_value() ? attempt->version : 0)
              << " current=" << app.document().currentFrameVersion() << " forcedLayer="
              << (attempt.has_value() && attempt->dragPreview.has_value() &&
                  attempt->dragPreview->forceLayerRasterization)
              << " displayed=" << EditorShellTestAccess::DisplayedDocVersion(shell);
      }
      const tests::HangGuard guard;
      EXPECT_TRUE(
          shell.renderWorkerForReplay().waitUntilNoRenderInFlightForTesting(guard.deadline()));
      return posted;
    };
    constexpr int kSettleFrames = 3;
    int settleFrames = 0;
    while (settleFrames < kSettleFrames && stillFrame(settleFrames) > 0) {
      ++settleFrames;
    }
    ASSERT_LT(settleFrames, kSettleFrames)
        << "every held-still frame posted another render:" << posts.str();
    int postedWhileStill = 0;
    for (int frame = 0; frame < 8; ++frame) {
      postedWhileStill += stillFrame(kSettleFrames + frame);
    }
    EXPECT_EQ(postedWhileStill, 0)
        << "a held drag that does not move re-rendered an unchanged document:" << posts.str();
    const LayerInspectorStatusReadback still = shell.layerInspectorStatusForReadback();
    EXPECT_EQ(still.displayedDocVersion, app.document().currentFrameVersion());
  }
  EditorShellTestAccess::EndSelectedShapeDrag(shell, start + Vector2d(24.0, 0.0));
  EditorShellTestAccess::SetRequestRenderAtEndOfFrame(shell);
  runFrame();
  awaitPresentation();
}

TEST(EditorShellTest, DragMutationWaitsForQueuedRenderToConsumeItsDocument) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kInitialSvg, "initial.svg"));
  ASSERT_THAT(shell.valid(), testing::IsTrue());
  EditorShellTestAccess::ConfigureViewport(shell, Box2d::FromXYWH(0.0, 0.0, 120.0, 80.0));
  EditorApp& app = EditorShellTestAccess::App(shell);
  svg::SVGDocument& document = app.document().document();
  auto target = document.querySelector("#target");
  ASSERT_THAT(target, testing::Ne(std::nullopt));
  app.setSelection(*target);
  ASSERT_THAT(EditorShellTestAccess::BeginSelectedShapeDrag(
                  shell, Vector2d(20.0, 20.0), Box2d::FromXYWH(10.0, 12.0, 40.0, 24.0)),
              testing::IsTrue());
  document.setThreadingMode(svg::ThreadingMode::ConcurrentDom);
  const std::uint64_t submittedVersion = app.document().currentFrameVersion();
  {
    // INVARIANT: Stop the worker before document acquisition so UI write guards remain available.
    const auto holdWorkerAccess = document.writeAccess();
    RenderWorker& renderer =
        EditorShellTestAccess::BeginDelayedRender(shell, std::chrono::milliseconds(0));
    ASSERT_THAT(renderer.isBusy(), testing::IsTrue());
    EXPECT_THAT(EditorShellTestAccess::MoveSelectedShapeDrag(shell, Vector2d(60.0, 40.0)),
                testing::IsFalse());
    EXPECT_EQ(app.document().currentFrameVersion(), submittedVersion);
    EXPECT_THAT(app.document().hasPendingMutations(), testing::IsTrue());
  }
  RenderWorker& renderer = shell.renderWorkerForReplay();
  ASSERT_THAT(tests::WaitForNoRenderInFlight(renderer), testing::IsTrue());
  std::ignore = renderer.pollResult();
  EXPECT_THAT(EditorShellTestAccess::MoveSelectedShapeDrag(shell, Vector2d(60.0, 40.0)),
              testing::IsTrue());
  EXPECT_EQ(app.document().currentFrameVersion(), submittedVersion + 1);
  EXPECT_THAT(app.document().hasPendingMutations(), testing::IsFalse());
  EXPECT_THAT(target->cast<svg::SVGGraphicsElement>().transform(),
              testing::Eq(Transform2d::Translate(Vector2d(40.0, 20.0))));
}

TEST(EditorShellTest, CoalescedFinalPointerAndReleaseCommitTheFinalPoseAndUndo) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kInitialSvg, "coalesced-release.svg"));
  ASSERT_TRUE(shell.valid());
  EditorShellTestAccess::ConfigureViewport(shell, Box2d::FromXYWH(0, 0, 120, 80));
  EditorApp& app = EditorShellTestAccess::App(shell);
  const auto target = app.document().document().querySelector("#target");
  ASSERT_TRUE(target.has_value());
  app.setSelection(*target);
  ASSERT_TRUE(EditorShellTestAccess::BeginSelectedShapeDrag(shell, Vector2d(20, 20),
                                                            Box2d::FromXYWH(10, 12, 40, 24)));
  ImGuiIO& io = ImGui::GetIO();
  const bool oldTrickle = io.ConfigInputTrickleEventQueue;
  io.ConfigInputTrickleEventQueue = false;
  const auto startScreen = shell.viewportForReadback().documentToScreen(Vector2d(20, 20));
  io.AddMousePosEvent(static_cast<float>(startScreen.x), static_cast<float>(startScreen.y));
  io.AddMouseButtonEvent(0, true);
  window.beginFrame();
  window.endFrame();
  ASSERT_TRUE(EditorShellTestAccess::MoveSelectedShapeDrag(shell, Vector2d(38, 32)));
  const auto finalScreen = shell.viewportForReadback().documentToScreen(Vector2d(52, 40));
  io.AddMousePosEvent(static_cast<float>(finalScreen.x), static_cast<float>(finalScreen.y));
  io.AddMouseButtonEvent(0, false);
  window.beginFrame();
  EXPECT_TRUE(ImGui::IsMouseReleased(ImGuiMouseButton_Left));
  EXPECT_FALSE(ImGui::IsMouseDown(ImGuiMouseButton_Left));
  EditorShellTestAccess::UpdateSelectionDrag(shell);
  window.endFrame();
  io.ConfigInputTrickleEventQueue = oldTrickle;
  const Transform2d expected = Transform2d::Translate(Vector2d(32, 20));
  const auto presentation =
      EditorShellTestAccess::Coordinator(shell).compositedPresentation().diagnostics();
  ASSERT_TRUE(presentation.settlingPreview.has_value());
  EXPECT_EQ(presentation.settlingPreview->translation, Vector2d(32, 20));
  ASSERT_EQ(presentation.settlingPreview->poses.size(), 1u);
  EXPECT_EQ(presentation.settlingPreview->poses.front().documentFromElement, expected);
  ASSERT_TRUE(tests::WaitForNoRenderInFlight(shell.renderWorkerForReplay()));
  std::ignore = app.flushFrame();
  EXPECT_EQ(target->cast<svg::SVGGraphicsElement>().transform(), expected);
  EXPECT_EQ(app.undoTimeline().entryCount(), 1u);
  app.undo();
  ASSERT_TRUE(app.flushFrame());
  EXPECT_EQ(target->cast<svg::SVGGraphicsElement>().transform(), Transform2d());
  app.redo();
  ASSERT_TRUE(app.flushFrame());
  EXPECT_EQ(target->cast<svg::SVGGraphicsElement>().transform(), expected);
}

TEST(EditorShellTest, SelectDragKeepsFullPathChrome) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kInitialSvg, "initial.svg"));
  ASSERT_TRUE(shell.valid());
  EditorShellTestAccess::ConfigureViewport(shell, Box2d::FromXYWH(0.0, 0.0, 120.0, 80.0));

  EditorShellTestAccess::App(shell).setSelection(
      *EditorShellTestAccess::App(shell).document().document().querySelector("#target"));
  RunFramesUntilDisplayedSelectionBounds(window, shell);

  shell.queueDocumentSpaceReplayInputForTesting(EditorShellDocumentReplayInput{
      .documentPoint = Vector2d(20.0, 20.0),
      .leftMouseDown = true,
      .leftMousePressed = true,
      .hitElementId = std::string("target"),
  });
  EditorShellTestAccess::ApplyPendingDocumentSpaceReplayInput(shell);
  EXPECT_EQ(EditorShellTestAccess::SelectionChromeDetailForActiveTool(shell),
            SelectionChromeDetail::Full);

  shell.queueDocumentSpaceReplayInputForTesting(EditorShellDocumentReplayInput{
      .documentPoint = Vector2d(30.0, 30.0),
      .leftMouseDown = true,
      .hitElementId = std::string("target"),
  });
  EditorShellTestAccess::ApplyPendingDocumentSpaceReplayInput(shell);
  EXPECT_EQ(EditorShellTestAccess::SelectionChromeDetailForActiveTool(shell),
            SelectionChromeDetail::Full);
  RunShellFrame(window, shell);
  EXPECT_THAT(EditorShellTestAccess::SelectionChromePathCount(shell), ::testing::Gt(0u));
}

TEST(EditorShellTest, SelectDoubleClickOnTextSwitchesToTextEditingAtClick) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kInitialSvg, "initial.svg"));
  ASSERT_TRUE(shell.valid());
  auto label = EditorShellTestAccess::App(shell).document().document().querySelector("#label");
  ASSERT_TRUE(label.has_value());
  svg::SVGTextElement labelText = label->cast<svg::SVGTextElement>();
  const Box2d extent =
      labelText.withWriteAccess([&labelText](svg::DocumentWriteAccess&, EntityHandle) {
        return ValueOrTestFailure(labelText.getExtentOfChar(2u));
      });
  const Vector2d clickPoint(extent.topLeft.x + extent.size().x * 0.25,
                            extent.topLeft.y + extent.size().y * 0.5);
  MouseModifiers modifiers;
  modifiers.doubleClick = true;
  shell.queueDocumentSpaceReplayInputForTesting(EditorShellDocumentReplayInput{
      .documentPoint = clickPoint,
      .leftMouseDown = true,
      .leftMousePressed = true,
      .modifiers = modifiers,
      .hitElementId = std::string("label"),
  });
  EditorShellTestAccess::ApplyPendingDocumentSpaceReplayInput(shell);

  EXPECT_TRUE(EditorShellTestAccess::ActiveToolIsText(shell));
  EXPECT_TRUE(EditorShellTestAccess::TextToolIsEditing(shell));
  EXPECT_EQ(EditorShellTestAccess::TextToolCaretIndex(shell), 2u);
  const FormatBarState before = EditorShellTestAccess::ComputeFormatBarState(shell);
  EXPECT_TRUE(before.visible);
  EditorShellTestAccess::ToggleTextBold(shell);
  EditorShellTestAccess::ToggleTextItalic(shell);
  EditorShellTestAccess::ToggleTextUnderline(shell);
  const FormatBarState after = EditorShellTestAccess::ComputeFormatBarState(shell);
  EXPECT_TRUE(after.bold);
  EXPECT_TRUE(after.italic);
  EXPECT_TRUE(after.underline);
}

TEST(EditorShellTest, SelectToolShortcutsComposeTextBoldItalicAndUnderline) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kInitialSvg, "shortcut-text.svg"));
  ASSERT_TRUE(shell.valid());
  ASSERT_TRUE(EditorShellTestAccess::ActiveToolIsSelect(shell));
  EditorApp& app = EditorShellTestAccess::App(shell);
  const auto label = app.document().document().querySelector("#label");
  ASSERT_TRUE(label.has_value());
  app.setSelection(*label);

  DriveGlobalShortcut(shell, {ImGuiKey_B}, /*ctrl=*/false, /*shift=*/false, /*super=*/true);
  EXPECT_EQ(label->getAttribute("font-weight"), "bold");
  EXPECT_EQ(app.undoTimeline().entryCount(), 1u);
  DriveGlobalShortcut(shell, {ImGuiKey_I}, /*ctrl=*/false, /*shift=*/false, /*super=*/true);
  EXPECT_EQ(label->getAttribute("font-weight"), "bold");
  EXPECT_EQ(label->getAttribute("font-style"), "italic");
  EXPECT_EQ(app.undoTimeline().entryCount(), 2u);
  DriveGlobalShortcut(shell, {ImGuiKey_U}, /*ctrl=*/false, /*shift=*/false, /*super=*/true);
  EXPECT_EQ(label->getAttribute("text-decoration"), "underline");
  EXPECT_EQ(app.undoTimeline().entryCount(), 3u);
  ASSERT_TRUE(EditorShellTestAccess::ActiveToolIsSelect(shell));

  DriveGlobalShortcut(shell, {ImGuiKey_B}, /*ctrl=*/false, /*shift=*/false, /*super=*/true);
  EXPECT_EQ(label->getAttribute("font-weight"), "normal");
  EXPECT_EQ(label->getAttribute("font-style"), "italic");
  EXPECT_EQ(label->getAttribute("text-decoration"), "underline");
  EXPECT_EQ(app.undoTimeline().entryCount(), 4u);

  DriveGlobalShortcut(shell, {ImGuiKey_I}, /*ctrl=*/false, /*shift=*/false, /*super=*/true,
                      /*textInputActive=*/true);
  EXPECT_EQ(label->getAttribute("font-style"), "italic");
  EXPECT_EQ(app.undoTimeline().entryCount(), 4u);
}

TEST(EditorShellTest, SelectToolFormattingShortcutRecordsUndo) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kInitialSvg, "shortcut-undo.svg"));
  ASSERT_TRUE(shell.valid());
  EditorApp& app = EditorShellTestAccess::App(shell);
  const auto label = app.document().document().querySelector("#label");
  ASSERT_TRUE(label.has_value());
  app.setSelection(*label);
  const std::string before(app.document().document().source());

  DriveGlobalShortcut(shell, {ImGuiKey_B}, /*ctrl=*/false, /*shift=*/false, /*super=*/true);
  EXPECT_EQ(app.undoTimeline().entryCount(), 1u);
  EXPECT_EQ(app.document().document().querySelector("#label")->getAttribute("font-weight"), "bold");

  app.undo();
  ASSERT_TRUE(app.flushFrame());
  EXPECT_EQ(app.document().document().source(), before);
  EXPECT_TRUE(app.hasSelection());
  app.redo();
  ASSERT_TRUE(app.flushFrame());
  EXPECT_EQ(app.document().document().querySelector("#label")->getAttribute("font-weight"), "bold");
}

TEST(EditorShellTest, TextToolFamilyChangeUsesOneSessionUndo) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kInitialSvg, "family-session-undo.svg"));
  ASSERT_TRUE(shell.valid());
  EditorApp& app = EditorShellTestAccess::App(shell);
  const auto label = app.document().document().querySelector("#label");
  ASSERT_TRUE(label.has_value());
  svg::SVGTextElement labelText = label->cast<svg::SVGTextElement>();
  const Box2d extent =
      labelText.withWriteAccess([&labelText](svg::DocumentWriteAccess&, EntityHandle) {
        return ValueOrTestFailure(labelText.getExtentOfChar(2u));
      });
  MouseModifiers modifiers;
  modifiers.doubleClick = true;
  shell.queueDocumentSpaceReplayInputForTesting(EditorShellDocumentReplayInput{
      .documentPoint = extent.topLeft + extent.size() * 0.5,
      .leftMouseDown = true,
      .leftMousePressed = true,
      .modifiers = modifiers,
      .hitElementId = std::string("label"),
  });
  EditorShellTestAccess::ApplyPendingDocumentSpaceReplayInput(shell);
  ASSERT_TRUE(EditorShellTestAccess::TextToolIsEditing(shell));
  const std::string before(app.document().document().source());
  const FormatBarState state = EditorShellTestAccess::ComputeFormatBarState(shell);
  FormatBarActions actions;
  actions.setFontFamily = true;
  actions.fontFamily = "Fira Code";
  EditorShellTestAccess::ApplyFormatBarActions(shell, state, actions);
  EXPECT_EQ(app.undoTimeline().entryCount(), 0u)
      << "the active text session owns family changes until commit";
  ASSERT_TRUE(EditorShellTestAccess::CommitTextEditing(shell));
  EXPECT_EQ(app.undoTimeline().entryCount(), 1u);
  app.undo();
  ASSERT_TRUE(app.flushFrame());
  EXPECT_EQ(app.document().document().source(), before);
  app.redo();
  ASSERT_TRUE(app.flushFrame());
  EXPECT_EQ(app.document().document().querySelector("#label")->getAttribute("font-family"),
            "Fira Code");
}

TEST(EditorShellTest, DocumentSpaceReplayInputRoutesTextToolPlainClickCreatesNothing) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kInitialSvg, "initial.svg"));
  ASSERT_TRUE(shell.valid());
  const std::string sourceBefore(EditorShellTestAccess::App(shell).document().document().source());

  DriveGlobalShortcut(shell, {ImGuiKey_T});
  ASSERT_TRUE(EditorShellTestAccess::ActiveToolIsText(shell));

  shell.queueDocumentSpaceReplayInputForTesting(EditorShellDocumentReplayInput{
      .documentPoint = Vector2d(30.0, 40.0),
      .leftMouseDown = true,
      .leftMousePressed = true,
  });
  EditorShellTestAccess::ApplyPendingDocumentSpaceReplayInput(shell);
  shell.queueDocumentSpaceReplayInputForTesting(EditorShellDocumentReplayInput{
      .documentPoint = Vector2d(30.0, 40.0),
      .leftMouseReleased = true,
  });
  EditorShellTestAccess::ApplyPendingDocumentSpaceReplayInput(shell);

  EXPECT_FALSE(EditorShellTestAccess::App(shell).selectedElement().has_value());
  EXPECT_TRUE(EditorShellTestAccess::ActiveToolIsText(shell));
  EXPECT_EQ(EditorShellTestAccess::App(shell).document().document().source(), sourceBefore);
}

TEST(EditorShellTest, DocumentSpaceReplayInputRoutesTextToolDoubleClick) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kInitialSvg, "initial.svg"));
  ASSERT_TRUE(shell.valid());
  DriveGlobalShortcut(shell, {ImGuiKey_T});
  ASSERT_TRUE(EditorShellTestAccess::ActiveToolIsText(shell));

  MouseModifiers doubleClick;
  doubleClick.doubleClick = true;
  shell.queueDocumentSpaceReplayInputForTesting(EditorShellDocumentReplayInput{
      .documentPoint = Vector2d(30.0, 40.0),
      .leftMouseDown = true,
      .leftMousePressed = true,
      .modifiers = doubleClick,
  });
  EditorShellTestAccess::ApplyPendingDocumentSpaceReplayInput(shell);
  shell.queueDocumentSpaceReplayInputForTesting(EditorShellDocumentReplayInput{
      .documentPoint = Vector2d(30.0, 40.0),
      .leftMouseReleased = true,
  });
  EditorShellTestAccess::ApplyPendingDocumentSpaceReplayInput(shell);

  ASSERT_TRUE(EditorShellTestAccess::App(shell).selectedElement().has_value());
  const svg::SVGElement selected = *EditorShellTestAccess::App(shell).selectedElement();
  EXPECT_EQ(selected.type(), svg::ElementType::Text);
  ASSERT_TRUE(selected.getAttribute("x").has_value());
  EXPECT_EQ(*selected.getAttribute("x"), "30");
  ASSERT_TRUE(selected.getAttribute("y").has_value());
  EXPECT_EQ(*selected.getAttribute("y"), "40");
  EXPECT_TRUE(EditorShellTestAccess::ActiveToolIsText(shell));
  EXPECT_NE(EditorShellTestAccess::App(shell).document().document().source().find(R"(<text)"),
            std::string_view::npos);
}

TEST(EditorShellTest, DocumentSpaceReplayInputRoutesPenPressReleaseAndHover) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kInitialSvg, "initial.svg"));
  ASSERT_TRUE(shell.valid());
  DriveGlobalShortcut(shell, {ImGuiKey_P});
  ASSERT_TRUE(EditorShellTestAccess::ActiveToolIsPen(shell));

  shell.queueDocumentSpaceReplayInputForTesting(EditorShellDocumentReplayInput{
      .documentPoint = Vector2d(5.0, 6.0),
      .leftMouseDown = true,
      .leftMousePressed = true,
  });
  EditorShellTestAccess::ApplyPendingDocumentSpaceReplayInput(shell);

  EXPECT_TRUE(EditorShellTestAccess::PenToolIsDrafting(shell));
  EXPECT_TRUE(EditorShellTestAccess::PenToolIsDraggingAnchor(shell));
  EXPECT_FALSE(EditorShellTestAccess::PenToolActivePathData(shell).empty());

  shell.queueDocumentSpaceReplayInputForTesting(EditorShellDocumentReplayInput{
      .documentPoint = Vector2d(10.0, 12.0),
      .leftMouseDown = true,
  });
  EditorShellTestAccess::ApplyPendingDocumentSpaceReplayInput(shell);

  EXPECT_TRUE(EditorShellTestAccess::PenDragFlushedThisFrame(shell));
  EXPECT_TRUE(EditorShellTestAccess::PenToolIsDrafting(shell));
  EXPECT_TRUE(EditorShellTestAccess::PenToolIsDraggingAnchor(shell));

  shell.queueDocumentSpaceReplayInputForTesting(EditorShellDocumentReplayInput{
      .documentPoint = Vector2d(5.0, 6.0),
      .leftMouseReleased = true,
  });
  EditorShellTestAccess::ApplyPendingDocumentSpaceReplayInput(shell);

  EXPECT_TRUE(EditorShellTestAccess::PenToolIsDrafting(shell));
  EXPECT_FALSE(EditorShellTestAccess::PenToolIsDraggingAnchor(shell));
  EXPECT_FALSE(EditorShellTestAccess::PenToolActivePathData(shell).empty());
  EXPECT_NE(EditorShellTestAccess::App(shell).document().document().source().find("<path"),
            std::string_view::npos);

  shell.queueDocumentSpaceReplayInputForTesting(EditorShellDocumentReplayInput{
      .documentPoint = Vector2d(18.0, 24.0),
  });
  EditorShellTestAccess::ApplyPendingDocumentSpaceReplayInput(shell);

  EXPECT_TRUE(EditorShellTestAccess::PenToolIsDrafting(shell));
}

TEST(EditorShellTest, PenPreviewTracksLatestPointerBeforeBusyRendererPublishes) {
  auto windowOptions =
      TestWindowOptions({.title = "Pen live preview", .initialWidth = 640, .initialHeight = 480});
  windowOptions.forceOffscreenRenderTarget = true;
  windowOptions.enableFramebufferReadback = true;
  gui::EditorWindow window(windowOptions);
  ASSERT_TRUE(window.valid());
  EditorShell shell(
      window,
      OptionsWithSource(
          R"(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100"><rect id="render-demand" x="-100" width="1" height="1"/></svg>)"));
  ASSERT_TRUE(shell.valid());
  DriveGlobalShortcut(shell, {ImGuiKey_P});
  const auto input = [&](Vector2d point, bool down, bool press, bool release) {
    shell.queueDocumentSpaceReplayInputForTesting(
        EditorShellDocumentReplayInput{.documentPoint = point,
                                       .leftMouseDown = down,
                                       .leftMousePressed = press,
                                       .leftMouseReleased = release});
    EditorShellTestAccess::ApplyPendingDocumentSpaceReplayInput(shell);
  };
  input({10, 20}, true, true, false);
  input({10, 20}, false, false, true);
  input({50, 20}, true, true, false);
  EditorApp& app = EditorShellTestAccess::App(shell);
  for (const tests::HangGuard guard; guard.active();) {
    RunShellFrame(window, shell);
    if (!EditorShellTestAccess::RendererBusy(shell) && !app.document().hasPendingMutations() &&
        EditorShellTestAccess::DisplayedDocVersion(shell) == app.document().currentFrameVersion()) {
      break;
    }
  }
  const auto oldFrame = EditorShellTestAccess::Coordinator(shell).framePresentation();
  ASSERT_NE(oldFrame, nullptr);
  ASSERT_THAT(oldFrame->replacementPaint(), testing::Ne(std::nullopt));
  using Barrier = RenderWorker::CompletionBarrier;
  struct ReleaseBarrier {
    ~ReleaseBarrier() { (void)RenderWorker::releaseCompletionBarrierForTesting(); }
  } releaseBarrier;
  EXPECT_EQ(RenderWorker::requestCompletionBarrierForTesting(), Barrier::Off);
  RenderWorker::armRequestedCompletionBarrierForTesting();
  // INVARIANT: Edit an off-canvas sibling so the selected path's retained pixels stay valid.
  app.applyMutation(EditorCommand::SetAttributeCommand(
      *app.document().document().querySelector("#render-demand"), "x", "-101"));
  ASSERT_TRUE(app.flushFrame());
  RenderWorker& renderer =
      EditorShellTestAccess::BeginDelayedRender(shell, std::chrono::milliseconds(0));
  for (const tests::HangGuard guard;
       RenderWorker::completionBarrierForTesting() != Barrier::Holding && guard.active();) {
    std::this_thread::sleep_for(tests::kPollInterval);
  }
  ASSERT_EQ(RenderWorker::completionBarrierForTesting(), Barrier::Holding);
  ASSERT_TRUE(renderer.isBusy());
  const auto began = std::chrono::steady_clock::now();
  input({60, 40}, true, false, false);
  input({80, 60}, true, false, false);
  RunShellFrame(window, shell);
  RecordProperty("latest_pointer_frame_us", std::chrono::duration_cast<std::chrono::microseconds>(
                                                std::chrono::steady_clock::now() - began)
                                                .count());
  ASSERT_TRUE(renderer.isBusy()) << "Latest pointer must be presented before the worker publishes";
  EXPECT_FALSE(app.document().hasPendingMutations());
  const auto frame = EditorShellTestAccess::Coordinator(shell).framePresentation();
  ASSERT_NE(frame, nullptr);
  ASSERT_THAT(frame->replacementPaint(), testing::Ne(std::nullopt));
  const Path latest = PathBuilder().moveTo({10, 20}).curveTo({10, 20}, {20, -20}, {50, 20}).build();
  EXPECT_THAT(frame->replacementPaint()->livePathPreview->pathDoc, testing::Eq(latest));
  EXPECT_THAT(frame->replacementPaint()->livePathPreview->pathDoc,
              testing::Ne(oldFrame->replacementPaint()->livePathPreview->pathDoc));
  const auto screenshot = CaptureShellFrame(window, shell);
  ASSERT_FALSE(screenshot.empty());
  if (const char* output = std::getenv("TEST_UNDECLARED_OUTPUTS_DIR")) {
    const auto file = std::filesystem::path(output) / "pen_latest_pointer_while_busy.png";
    EXPECT_TRUE(svg::RendererImageIO::writeRgbaPixelsToPngFile(
        file.string().c_str(), screenshot.pixels, screenshot.dimensions.x, screenshot.dimensions.y,
        screenshot.rowBytes / 4u));
  }
  input({90, 60}, false, false, true);
  EXPECT_FALSE(app.document().hasPendingMutations());
  RunShellFrame(window, shell);
  const Path released = EditorShellTestAccess::Coordinator(shell)
                            .framePresentation()
                            ->replacementPaint()
                            ->livePathPreview->pathDoc;
  EditorShellTestAccess::BufferPendingClick(shell, {200, 100});
  input({200, 100}, true, false, false);
  input({220, 120}, false, false, true);
  EXPECT_TRUE(EditorShellTestAccess::HasPendingClick(shell));
  EXPECT_THAT(*EditorShellTestAccess::PenPreviewPath(shell), testing::Eq(released));
  RunShellFrame(window, shell);
  EXPECT_EQ(RenderWorker::releaseCompletionBarrierForTesting(), Barrier::Holding);
  ASSERT_TRUE(tests::WaitForNoRenderInFlight(renderer));
  for (const tests::HangGuard guard; guard.active();) {
    RunShellFrame(window, shell);
    if (!EditorShellTestAccess::RendererBusy(shell) && !app.document().hasPendingMutations() &&
        !EditorShellTestAccess::PenToolIsDraggingAnchor(shell) &&
        EditorShellTestAccess::DisplayedDocVersion(shell) == app.document().currentFrameVersion()) {
      break;
    }
  }
  EXPECT_FALSE(EditorShellTestAccess::PenToolIsDraggingAnchor(shell));
  EXPECT_THAT(
      std::string(app.document().document().querySelector("path")->getAttribute("d")->str()),
      testing::HasSubstr("10 -20 50 20"));
  EXPECT_THAT(
      std::string(app.document().document().querySelector("path")->getAttribute("d")->str()),
      testing::HasSubstr("200 100"));
}

TEST(EditorShellTest, DeferredExistingPenEditsSettleBeforeTheNextPressAndKeepSeparateUndo) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  ASSERT_TRUE(window.valid());
  const std::string source =
      R"(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100"><path id="p" d="M10 20 L50 20" fill="none" stroke="black"/><rect id="render-demand" x="-100" width="1" height="1"/></svg>)";
  EditorShell shell(window, OptionsWithSource(source));
  ASSERT_TRUE(shell.valid());
  DriveGlobalShortcut(shell, {ImGuiKey_P});
  EditorApp& app = EditorShellTestAccess::App(shell);
  app.setSelection(*app.document().document().querySelector("#p"));
  const auto input = [&](Vector2d point, bool down, bool press, bool release) {
    shell.queueDocumentSpaceReplayInputForTesting(
        EditorShellDocumentReplayInput{.documentPoint = point,
                                       .leftMouseDown = down,
                                       .leftMousePressed = press,
                                       .leftMouseReleased = release,
                                       .modifiers = MouseModifiers{.command = true}});
    EditorShellTestAccess::ApplyPendingDocumentSpaceReplayInput(shell);
  };
  input({10, 20}, true, true, false);
  for (const tests::HangGuard guard; guard.active();) {
    RunShellFrame(window, shell);
    if (!EditorShellTestAccess::RendererBusy(shell) && !app.document().hasPendingMutations()) {
      break;
    }
  }
  using Barrier = RenderWorker::CompletionBarrier;
  struct ReleaseBarrier {
    ~ReleaseBarrier() { (void)RenderWorker::releaseCompletionBarrierForTesting(); }
  } releaseBarrier;
  EXPECT_EQ(RenderWorker::requestCompletionBarrierForTesting(), Barrier::Off);
  RenderWorker::armRequestedCompletionBarrierForTesting();
  app.applyMutation(EditorCommand::SetAttributeCommand(
      *app.document().document().querySelector("#render-demand"), "x", "-101"));
  ASSERT_TRUE(app.flushFrame());
  RenderWorker& renderer =
      EditorShellTestAccess::BeginDelayedRender(shell, std::chrono::milliseconds(0));
  for (const tests::HangGuard guard;
       RenderWorker::completionBarrierForTesting() != Barrier::Holding && guard.active();) {
    std::this_thread::sleep_for(tests::kPollInterval);
  }
  ASSERT_EQ(RenderWorker::completionBarrierForTesting(), Barrier::Holding);
  input({20, 20}, true, false, false);
  input({30, 20}, false, false, true);
  EditorShellTestAccess::BufferPendingClick(shell, {50, 20}, MouseModifiers{.command = true});
  RunShellFrame(window, shell);
  EXPECT_TRUE(EditorShellTestAccess::HasPendingClick(shell));
  EXPECT_THAT(app.document().document().querySelector("#p")->getAttribute("d"),
              testing::Optional(testing::Eq(RcString("M10 20 L50 20"))));
  EXPECT_EQ(RenderWorker::releaseCompletionBarrierForTesting(), Barrier::Holding);
  ASSERT_TRUE(tests::WaitForNoRenderInFlight(renderer));
  const Vector2d nextScreen = shell.viewportForReadback().documentToScreen({50, 20});
  ImGui::GetIO().AddMousePosEvent(nextScreen.x, nextScreen.y);
  ImGui::GetIO().AddMouseButtonEvent(0, true);
  for (const tests::HangGuard guard; guard.active();) {
    RunShellFrame(window, shell);
    if (!EditorShellTestAccess::HasPendingClick(shell)) {
      break;
    }
  }
  const std::string firstSource(app.document().document().source());
  EXPECT_THAT(app.document().document().querySelector("#p")->getAttribute("d"),
              testing::Optional(testing::Eq(RcString("M 30 20 L 50 20"))));
  EXPECT_EQ(app.undoTimeline().entryCount(), 1u);
  input({70, 20}, true, false, false);
  input({80, 20}, false, false, true);
  ImGui::GetIO().AddMouseButtonEvent(0, false);
  for (const tests::HangGuard guard; guard.active();) {
    RunShellFrame(window, shell);
    if (!EditorShellTestAccess::RendererBusy(shell) && !app.document().hasPendingMutations() &&
        !EditorShellTestAccess::PenToolIsDraggingAnchor(shell)) {
      break;
    }
  }
  const std::string finalSource(app.document().document().source());
  EXPECT_THAT(app.document().document().querySelector("#p")->getAttribute("d"),
              testing::Optional(testing::Eq(RcString("M 30 20 L 80 20"))));
  EXPECT_EQ(app.undoTimeline().entryCount(), 2u);
  app.undo();
  (void)app.flushFrame();
  EXPECT_EQ(app.document().document().source(), firstSource);
  app.undo();
  (void)app.flushFrame();
  EXPECT_THAT(app.document().document().querySelector("#p")->getAttribute("d"),
              testing::Optional(testing::Eq(RcString("M10 20 L50 20"))));
  app.redo();
  (void)app.flushFrame();
  EXPECT_EQ(app.document().document().source(), firstSource);
  app.redo();
  (void)app.flushFrame();
  EXPECT_EQ(app.document().document().source(), finalSource);
}

TEST(EditorShellTest, SourcePaneVisibilityRevealAndHoverRangesUseCurrentDocumentSource) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kStyledSvg, "styled.svg"));
  ASSERT_TRUE(shell.valid());
  auto target = EditorShellTestAccess::App(shell).document().document().querySelector("#target");
  ASSERT_TRUE(target.has_value());

  const std::vector<SourceByteRange> ranges =
      EditorShellTestAccess::SourceHoverRangesForElements(shell, {*target});
  ASSERT_FALSE(ranges.empty());
  EXPECT_LT(ranges.front().start, ranges.front().end);

  EditorShellTestAccess::SetSourcePaneVisible(shell, true);
  ASSERT_TRUE(EditorShellTestAccess::Source(shell).setHoverSourceRanges(ranges));
  EditorShellTestAccess::SetSourcePaneVisible(shell, false);
  EXPECT_FALSE(EditorShellTestAccess::SourcePaneVisible(shell));
  EXPECT_TRUE(EditorShellTestAccess::Source(shell).hoverSourceRanges().empty());

  EditorShellTestAccess::RevealSourceRange(shell, ranges.front());
  EXPECT_TRUE(EditorShellTestAccess::SourcePaneVisible(shell));
  EXPECT_TRUE(EditorShellTestAccess::Source(shell).nextFlashWakeSeconds().has_value());

  EditorShellTestAccess::Source(shell).setText("out of sync");
  EXPECT_TRUE(EditorShellTestAccess::SourceHoverRangesForElements(shell, {*target}).empty());
}

TEST(EditorShellTest, StyleFocusSelectionPathUsesSourceCursorContext) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kStyledSvg, "styled.svg"));
  ASSERT_TRUE(shell.valid());

  const std::string sourceText = EditorShellTestAccess::Source(shell).getText();
  const std::size_t styleOffset = sourceText.find("fill");
  ASSERT_NE(styleOffset, std::string::npos);

  std::optional<StyleFocus> styleFocus =
      EditorShellTestAccess::StyleFocusAtSourceOffset(shell, styleOffset);
  ASSERT_TRUE(styleFocus.has_value());
  EXPECT_FALSE(styleFocus->impactedElements.empty());

  TextEditor& source = EditorShellTestAccess::Source(shell);
  source.setSelection(source.getCoordinatesAtByteOffset(styleOffset),
                      source.getCoordinatesAtByteOffset(styleOffset));
  EditorShellTestAccess::ApplyStyleFocus(shell, *styleFocus);

  EXPECT_TRUE(EditorShellTestAccess::SourceFocusOriginatedInStyle(shell));
  EXPECT_FALSE(EditorShellTestAccess::App(shell).selectedElements().empty());

  EditorShellTestAccess::SetSourceFocusMode(shell, true);
  EXPECT_TRUE(EditorShellTestAccess::SourceFocusMode(shell));
  EXPECT_TRUE(EditorShellTestAccess::Source(shell).hasFocusPartition());
}

TEST(EditorShellTest, ReferenceHighlightPreviewCombinesElementsAndSourceRanges) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kReferencedSvg, "referenced.svg"));
  ASSERT_TRUE(shell.valid());
  auto target = EditorShellTestAccess::App(shell).document().document().querySelector("#target");
  ASSERT_TRUE(target.has_value());
  EditorShellTestAccess::App(shell).setSelection(*target);

  EditorShellTestAccess::RefreshReferenceHighlightSummaryIfNeeded(shell);
  const ReferenceHighlightSummary& summary = EditorShellTestAccess::ReferenceSummary(shell);
  EXPECT_EQ(summary.referencedElements.size(), 2u);
  EXPECT_TRUE(summary.referencingElements.empty());
  EXPECT_TRUE(EditorShellTestAccess::ReferenceHighlightElements(shell).empty());

  EditorShellTestAccess::SetReferenceHighlightChipHovered(shell, true);
  EXPECT_TRUE(EditorShellTestAccess::ReferenceHighlightChipHovered(shell));
  EXPECT_FALSE(EditorShellTestAccess::ReferenceHighlightActive(shell));
  EXPECT_EQ(EditorShellTestAccess::ReferenceHighlightElements(shell).size(), 2u);
  EXPECT_EQ(EditorShellTestAccess::CombinedSourcePreviewElements(shell).size(), 2u);
  EXPECT_EQ(EditorShellTestAccess::Source(shell).hoverSourceRanges().size(), 2u);

  EditorShellTestAccess::SetReferenceHighlightChipHovered(shell, false);
  EXPECT_FALSE(EditorShellTestAccess::ReferenceHighlightChipHovered(shell));
  EXPECT_TRUE(EditorShellTestAccess::Source(shell).hoverSourceRanges().empty());

  EditorShellTestAccess::SetReferenceHighlightChipHovered(shell, false);
  EXPECT_FALSE(EditorShellTestAccess::ReferenceHighlightChipHovered(shell));
}

TEST(EditorShellTest, ReferenceHighlightSummaryClearsForEmptySelection) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kReferencedSvg, "referenced.svg"));
  ASSERT_TRUE(shell.valid());

  EditorShellTestAccess::RefreshReferenceHighlightSummaryIfNeeded(shell);

  EXPECT_EQ(EditorShellTestAccess::ReferenceSummary(shell).totalCount(), 0u);
  EXPECT_EQ(EditorShellTestAccess::LastReferenceHighlightSelectionSize(shell), 0u);
  EXPECT_TRUE(EditorShellTestAccess::ReferenceHighlightElements(shell).empty());
  EXPECT_TRUE(EditorShellTestAccess::CombinedSourcePreviewElements(shell).empty());
}

// INVARIANT: A selection-triggered render must release the reference summary by completion.
// Waking every busy frame can starve browser GPU progress.
TEST(EditorShellTest, ReferenceHighlightWaitsForRendererWakeInsteadOfRequestingFrames) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kReferencedSvg, "referenced.svg"));
  ASSERT_TRUE(shell.valid());
  RenderWorker& renderer = shell.renderWorkerForReplay();
  const tests::HangGuard settleGuard;
  for (int frame = 0; frame < 40; ++frame) {
    RunShellFrame(window, shell);
    ASSERT_TRUE(renderer.waitUntilNoRenderInFlightForTesting(settleGuard.deadline()));
    if (frame >= 3 && !EditorShellTestAccess::RendererBusy(shell)) {
      break;
    }
  }
  ASSERT_FALSE(EditorShellTestAccess::RendererBusy(shell));

  renderer.setReplayDocumentAccessBlockedForTesting(true);
  EditorShellTestAccess::Coordinator(shell).requestPresentationRefresh();
  EditorShellTestAccess::SetRequestRenderAtEndOfFrame(shell);
  RunShellFrame(window, shell);
  ASSERT_TRUE(renderer.hasRenderInFlightForTesting());
  auto target = EditorShellTestAccess::App(shell).document().document().querySelector("#target");
  ASSERT_TRUE(target.has_value());
  EditorShellTestAccess::App(shell).setSelection(*target);

  std::uint64_t blockedWakeSerial = window.wakeEventLoopRequestSerialForTesting();
  int quietFrames = 0;
  for (int frame = 0; frame < 6 && quietFrames < 3; ++frame) {
    RunShellFrame(window, shell);
    const std::uint64_t wakeSerial = window.wakeEventLoopRequestSerialForTesting();
    quietFrames = wakeSerial == blockedWakeSerial ? quietFrames + 1 : 0;
    blockedWakeSerial = wakeSerial;
  }
  EXPECT_EQ(quietFrames, 3) << "the editor kept requesting frames while the render was running";
  EXPECT_EQ(EditorShellTestAccess::LastReferenceHighlightSelectionSize(shell), 0u);
  ASSERT_TRUE(renderer.hasRenderInFlightForTesting());

  // INVARIANT: Run frames only for outstanding wakes. Worker completion and warmup release
  // must carry the summary to readiness without incidental input.
  renderer.setReplayDocumentAccessBlockedForTesting(false);
  const tests::HangGuard completionGuard;
  std::uint64_t consumedWakeSerial = blockedWakeSerial;
  for (int frame = 0; frame < 20; ++frame) {
    if (EditorShellTestAccess::LastReferenceHighlightSelectionSize(shell) == 1u) {
      break;
    }
    while (window.wakeEventLoopRequestSerialForTesting() == consumedWakeSerial &&
           completionGuard.active()) {
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    ASSERT_GT(window.wakeEventLoopRequestSerialForTesting(), consumedWakeSerial)
        << "no wake before the hang guard expired: the demand-driven loop would park with a stale "
        << "reference summary (renderer busy=" << EditorShellTestAccess::RendererBusy(shell) << ")";
    consumedWakeSerial = window.wakeEventLoopRequestSerialForTesting();
    RunShellFrame(window, shell);
  }
  EXPECT_EQ(EditorShellTestAccess::LastReferenceHighlightSelectionSize(shell), 1u);
  EXPECT_EQ(EditorShellTestAccess::ReferenceSummary(shell).referencedElements.size(), 2u);
}

// INVARIANT: A busy worker can defer the sidebar refresh owed by sample adoption. Redrawing
// until idle can starve GPU work needed to finish the render and accept input.
TEST(EditorShellTest, SidebarRefreshWaitsForRendererWakeInsteadOfRequestingFrames) {
  // INVARIANT: Use desktop layout to exercise sidebar drawing and its owed refresh.
  gui::EditorWindow window(TestWindowOptions({
      .title = "Sidebar refresh behind a busy renderer",
      .initialWidth = 1600,
      .initialHeight = 900,
  }));
  if (!window.valid()) {
    GTEST_SKIP() << "Hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_TRUE(shell.valid());
  EditorShellTestAccess::SetAdaptiveUiLayout(shell, ComputeEditorAdaptiveUiLayout({
                                                        .windowWidth = 1600.0f,
                                                        .windowHeight = 900.0f,
                                                        .preferTouch = false,
                                                    }));
  ASSERT_FALSE(EditorShellTestAccess::AdaptiveUiLayout(shell).compactTouch());
  RenderWorker& renderer = shell.renderWorkerForReplay();
  // INVARIANT: An idle worker does not acknowledge the pending UI submission. Drain GPU work
  // as the native idle timer does before treating the presentation as complete.
  const tests::HangGuard settleGuard;
  for (int frame = 0; frame < 40; ++frame) {
    RunShellFrame(window, shell);
    ASSERT_TRUE(renderer.waitUntilNoRenderInFlightForTesting(settleGuard.deadline()));
    ASSERT_TRUE(tests::WaitUntil(
        [&] {
          window.pollIdleGpu();
          return !window.hasIdleGpuWork();
        },
        settleGuard.deadline()))
        << "the presented frame's GPU work never completed";
    if (frame >= 3 && !EditorShellTestAccess::RendererBusy(shell) &&
        EditorShellTestAccess::ForegroundPresentationAcknowledged(shell)) {
      break;
    }
  }
  ASSERT_FALSE(EditorShellTestAccess::RendererBusy(shell));
  EditorShellTestAccess::SetShowSamplePicker(shell, false);
  ASSERT_TRUE(EditorShellTestAccess::ForegroundPresentationAcknowledged(shell));

  renderer.setReplayDocumentAccessBlockedForTesting(true);
  EditorShellTestAccess::Coordinator(shell).requestPresentationRefresh();
  EditorShellTestAccess::SetRequestRenderAtEndOfFrame(shell);
  RunShellFrame(window, shell);
  ASSERT_TRUE(renderer.hasRenderInFlightForTesting());
  EditorShellTestAccess::SetSidebarSnapshotRefreshPending(shell, true);

  std::uint64_t blockedWakeSerial = window.wakeEventLoopRequestSerialForTesting();
  int quietFrames = 0;
  for (int frame = 0; frame < 6 && quietFrames < 3; ++frame) {
    RunShellFrame(window, shell);
    const std::uint64_t wakeSerial = window.wakeEventLoopRequestSerialForTesting();
    quietFrames = wakeSerial == blockedWakeSerial ? quietFrames + 1 : 0;
    blockedWakeSerial = wakeSerial;
  }
  EXPECT_EQ(quietFrames, 3) << "the editor kept requesting frames while the render was running";
  EXPECT_TRUE(EditorShellTestAccess::SidebarSnapshotRefreshPending(shell));
  ASSERT_TRUE(renderer.hasRenderInFlightForTesting());

  // INVARIANT: After initial work, only a real completion wake admits another frame. Native
  // idle GPU polling still runs without drawing, as in the event loop.
  renderer.setReplayDocumentAccessBlockedForTesting(false);
  const tests::HangGuard completionGuard;
  std::uint64_t consumedWakeSerial = blockedWakeSerial;
  auto nextGpuIdlePoll = std::chrono::steady_clock::now() + std::chrono::milliseconds(100);
  for (int frame = 0; frame < 20 && EditorShellTestAccess::SidebarSnapshotRefreshPending(shell);
       ++frame) {
    while (window.wakeEventLoopRequestSerialForTesting() == consumedWakeSerial &&
           completionGuard.active()) {
      // INVARIANT: Poll GPU completion without drawing when there is no wake, as the native idle
      // timer does. A synthetic frame would hide a missed completion wake.
      const auto now = std::chrono::steady_clock::now();
      if (window.hasIdleGpuWork() && now >= nextGpuIdlePoll) {
        window.pollIdleGpu();
        nextGpuIdlePoll = now + std::chrono::milliseconds(100);
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    ASSERT_GT(window.wakeEventLoopRequestSerialForTesting(), consumedWakeSerial)
        << "no wake before the hang guard: the demand-driven loop would park with the sidebar "
        << "refresh still owed (renderer busy=" << EditorShellTestAccess::RendererBusy(shell)
        << ")";
    consumedWakeSerial = window.wakeEventLoopRequestSerialForTesting();
    RunShellFrame(window, shell);
  }
  EXPECT_FALSE(EditorShellTestAccess::SidebarSnapshotRefreshPending(shell));
}

TEST(EditorShellTest, ShellGeometryHelpersClampToViewportAndSelectionCache) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kReferencedSvg, "referenced.svg"));
  ASSERT_TRUE(shell.valid());
  auto target = EditorShellTestAccess::App(shell).document().document().querySelector("#target");
  ASSERT_TRUE(target.has_value());
  EditorShellTestAccess::App(shell).setSelection(*target);
  EditorShellTestAccess::ConfigureViewport(shell, Box2d::FromXYWH(0.0, 0.0, 120.0, 80.0));
  EditorShellTestAccess::RefreshReferenceHighlightSummaryIfNeeded(shell);

  const std::optional<Box2d> sizeChip =
      EditorShellTestAccess::SelectionSizeChipScreenRect(shell, "40 x 24", Vector2d(30.0, 42.0));
  ASSERT_TRUE(sizeChip.has_value());
  EXPECT_GE(sizeChip->topLeft.x, 20.0);
  EXPECT_GE(sizeChip->topLeft.y, 30.0);

  const std::optional<Box2d> noSizeChip =
      EditorShellTestAccess::SelectionSizeChipScreenRect(shell, "", Vector2d(30.0, 42.0));
  EXPECT_FALSE(noSizeChip.has_value());

  EXPECT_FALSE(EditorShellTestAccess::ReferenceHighlightChipScreenRect(shell, "").has_value());
  EXPECT_FALSE(EditorShellTestAccess::ReferenceHighlightChipScreenRect(shell, "-> 2").has_value());

  const Box2d palette = EditorShellTestAccess::ToolPaletteScreenRect(shell, ImVec2(10.0f, 20.0f),
                                                                     ImVec2(500.0f, 300.0f));
  EXPECT_GT(palette.width(), 0.0);
  EXPECT_GT(palette.height(), 0.0);

  const EditorAdaptiveUiLayout compactLandscape = ComputeEditorAdaptiveUiLayout({
      .windowWidth = 844.0f,
      .windowHeight = 390.0f,
      .preferTouch = true,
  });
  EditorShellTestAccess::SetAdaptiveUiLayout(shell, compactLandscape);
  EditorShellTestAccess::SetCompactPanelVisible(shell, true);
  const Box2d compactPalette = EditorShellTestAccess::ToolPaletteScreenRect(
      shell, ImVec2(0.0f, compactLandscape.topBarHeight),
      ImVec2(844.0f, 390.0f - compactLandscape.topBarHeight));
  EXPECT_LE(compactPalette.bottomRight.x, compactLandscape.panelX);
  EXPECT_FLOAT_EQ(compactPalette.width(), 300.0f);
}

TEST(EditorShellTest, PendingPreviewRetriesWhenAdmissionWakePrecedesResultPolling) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_TRUE(shell.valid());
  const auto store = shell.fontCatalog().encodedStore();
  ASSERT_NE(store, nullptr);
  ASSERT_FALSE(svg::CatalogFontAssets().empty());
  const auto& asset = svg::CatalogFontAssets().front();
  auto admission = store->tryAcquireDecode(asset.contentId);
  ASSERT_EQ(admission.state, svg::FontFaceLoadState::Resolving);
  const auto requestWake = store->wakeRevision();
  auto result = EditorShellTestAccess::PendingSampleFontResult(
      shell,
      {.family = asset.family,
       .availability = shell.fontCatalog().availability(asset.family, {}),
       .state = svg::FontFaceLoadState::WaitingForAdmission},
      requestWake);

  // INVARIANT: Release the producer's document before using the preview so the test exercises
  // only the returned copy's lifetime.
  admission.reservation.reset();
  ASSERT_GT(store->wakeRevision(), requestWake);
  EditorShellTestAccess::ConsumePreviewResult(shell, std::move(result));
  ASSERT_EQ(EditorShellTestAccess::PendingSampleFontCount(shell), 1u);
  EXPECT_EQ(EditorShellTestAccess::FinishedSampleCount(shell), 0u);
  EditorShellTestAccess::RetryPendingFontPreviews(shell);
  EXPECT_EQ(EditorShellTestAccess::PendingSampleFontCount(shell), 0u);
  EXPECT_EQ(EditorShellTestAccess::FinishedSampleCount(shell), 0u)
      << "Admission eligibility schedules another attempt; it never marks fallback final";
}

TEST(EditorShellTest, HiddenPreviewCancelsItsWaitBeforeAdmissionRelease) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_TRUE(shell.valid());
  const auto store = shell.fontCatalog().encodedStore();
  ASSERT_FALSE(svg::CatalogFontAssets().empty());
  const auto& asset = svg::CatalogFontAssets().front();
  auto admission = store->tryAcquireDecode(asset.contentId);
  EditorShellTestAccess::ConsumePreviewResult(
      shell, EditorShellTestAccess::PendingSampleFontResult(
                 shell,
                 {.family = asset.family,
                  .availability = shell.fontCatalog().availability(asset.family, {}),
                  .state = svg::FontFaceLoadState::WaitingForAdmission},
                 store->wakeRevision()));
  ASSERT_EQ(EditorShellTestAccess::PendingSampleFontCount(shell), 1u);
  EditorShellTestAccess::SetShowSamplePicker(shell, false);
  EditorShellTestAccess::UpdateVisiblePreviewTasks(shell);
  admission.reservation.reset();
  EditorShellTestAccess::RetryPendingFontPreviews(shell);
  EXPECT_EQ(EditorShellTestAccess::PendingSampleFontCount(shell), 0u);
  EXPECT_EQ(EditorShellTestAccess::FinishedSampleCount(shell), 0u);
}

TEST(EditorShellTest, CancelledPreviewGenerationRejectsLateResultForTheSameCard) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_TRUE(shell.valid());
  auto oldResult = EditorShellTestAccess::PendingSampleFontResult(
      shell, {.family = "Inter", .state = svg::FontFaceLoadState::WaitingForBytes}, 0);
  EditorShellTestAccess::CancelPreviews(shell);
  auto currentResult = EditorShellTestAccess::PendingSampleFontResult(
      shell, {.family = "Inter", .state = svg::FontFaceLoadState::WaitingForBytes}, 0);
  EditorShellTestAccess::ConsumePreviewResult(shell, std::move(oldResult));
  EXPECT_EQ(EditorShellTestAccess::PendingSampleFontCount(shell), 0u);
  EditorShellTestAccess::ConsumePreviewResult(shell, std::move(currentResult));
  EXPECT_EQ(EditorShellTestAccess::PendingSampleFontCount(shell), 1u);
  EXPECT_EQ(EditorShellTestAccess::FinishedSampleCount(shell), 0u);
}

TEST(EditorShellTest, OutputFontDemandDeduplicatesAssetsAndCancelsAfterSourceMutation) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_TRUE(shell.valid());
  ASSERT_FALSE(svg::CatalogFontAssets().empty());
  const auto& asset = svg::CatalogFontAssets().front();
  const auto availability = shell.fontCatalog().availability(asset.family, {});
  const std::array<svg::FontFaceDependency, 2> faces = {
      svg::FontFaceDependency{
          .family = asset.family, .request = {.weight = 400}, .availability = availability},
      svg::FontFaceDependency{
          .family = asset.family, .request = {.weight = 700}, .availability = availability},
  };
  EditorShellTestAccess::RememberOutputFonts(shell, faces);
  EXPECT_EQ(EditorShellTestAccess::OutputFontDemandCount(shell), 1u);
  auto& app = EditorShellTestAccess::App(shell);
  const auto target = app.document().document().querySelector("#target");
  ASSERT_TRUE(target);
  app.setSelection(*target);
  ASSERT_TRUE(app.setAttributeOnSelection("fill", "red"));
  ASSERT_TRUE(app.flushFrame());
  EditorShellTestAccess::DrainOutputFonts(shell);
  EXPECT_EQ(EditorShellTestAccess::OutputFontDemandCount(shell), 0u);
  const auto fill = app.document().document().querySelector("#target")->getAttribute("fill");
  ASSERT_TRUE(fill);
  EXPECT_EQ(std::string_view(*fill), "red");
}

TEST(EditorShellTest, FormatBarSnapshotDoesNotWaitForDocumentWriter) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }
  EditorShell shell(
      window, OptionsWithSource(
                  R"(<svg xmlns="http://www.w3.org/2000/svg"><text id="label" font-family="serif"
      font-size="24" font-weight="bold">Hello</text></svg>)"));
  ASSERT_TRUE(shell.valid());
  EditorApp& app = EditorShellTestAccess::App(shell);
  auto text = app.document().document().querySelector("#label");
  ASSERT_TRUE(text.has_value());
  app.setSelection(*text);
  const FormatBarState before = EditorShellTestAccess::ComputeFormatBarState(shell);
  ASSERT_TRUE(before.visible);
  app.document().document().setThreadingMode(svg::ThreadingMode::ConcurrentDom);

  std::promise<void> writerReady;
  std::promise<void> releaseWriter;
  auto release = releaseWriter.get_future();
  auto writer = std::async(std::launch::async, [&] {
    auto access = app.document().document().writeAccess();
    writerReady.set_value();
    release.wait();
  });
  writerReady.get_future().wait();
  auto format = std::async(std::launch::async, [&] {
    const bool visible = EditorShellTestAccess::FormatBarShouldShow(shell);
    return std::make_pair(visible, EditorShellTestAccess::ComputeFormatBarState(shell));
  });
  const auto status = format.wait_for(std::chrono::milliseconds(100));
  releaseWriter.set_value();
  writer.get();
  const auto [visible, state] = format.get();
  EXPECT_EQ(status, std::future_status::ready);
  EXPECT_TRUE(visible);
  EXPECT_TRUE(state.visible);
  EXPECT_EQ(state.fontFamily, before.fontFamily);
  EXPECT_EQ(state.fontSize, before.fontSize);
  EXPECT_EQ(state.bold, before.bold);
}

// INVARIANT: An edit can drop computed style while the toolbar still draws from its cache.
// A second click must remain captured by the visible toolbar.
TEST(EditorShellTest, FormatBarKeepsItsInputRegionWhileAnEditAwaitsRestyle) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(
                                R"(<svg xmlns="http://www.w3.org/2000/svg"><g font-size="20">
      <text id="label">Hello</text></g></svg>)"));
  ASSERT_TRUE(shell.valid());
  EditorApp& app = EditorShellTestAccess::App(shell);
  auto text = app.document().document().querySelector("#label");
  ASSERT_TRUE(text.has_value());
  app.setSelection(*text);
  ASSERT_THAT(EditorShellTestAccess::ComputeFormatBarState(shell).visible, testing::IsTrue());

  ASSERT_THAT(app.setAttributeOnSelection("font-size", "30"), testing::IsTrue());
  ASSERT_THAT(app.flushFrame(), testing::IsTrue());
  ASSERT_THAT(text->computedStyleIfPresent(), testing::IsNull())
      << "precondition: the edit leaves the text without a computed style until restyled";

  const FormatBarState state = EditorShellTestAccess::ComputeFormatBarState(shell);
  EXPECT_THAT(state.visible, testing::IsTrue());
  EXPECT_THAT(EditorShellTestAccess::FormatBarShouldShow(shell), testing::Eq(state.visible));
}

TEST(EditorShellTest, AnimationPreviewDefersSidebarWorkUntilEditIsRestored) {
  gui::EditorWindow& window = AcquireReusableHiddenWindow();
  ASSERT_TRUE(window.valid());
  EditorShell shell(window, OptionsWithSource(
                                R"(<svg xmlns="http://www.w3.org/2000/svg" width="32" height="16">
        <rect width="8" height="8" fill="red">
          <animate attributeName="x" from="0" to="16" dur="2s"/>
        </rect>
      </svg>)"));
  ASSERT_TRUE(shell.valid());
  ASSERT_FALSE(EditorShellTestAccess::RendererBusy(shell));
  auto& document = EditorShellTestAccess::App(shell).document();
  const std::string source(document.document().source());
  window.beginFrame();
  EditorShellTestAccess::RenderSidebars(shell);
  window.endFrame();
  const auto inspections = EditorShellTestAccess::LayerThumbnailCacheInspections(shell);
  ASSERT_GT(inspections, 0u);
  const auto refreshCount = EditorShellTestAccess::LayerThumbnailRefreshCount(shell);
  const auto renderAttempts = EditorShellTestAccess::LayerThumbnailRenderAttempts(shell);

  EditorShellTestAccess::SetAnimationPreview(shell, true);
  EditorShellTestAccess::AdvanceAnimationPreview(shell, 10.0);
  ASSERT_TRUE(EditorShellTestAccess::IsAnimationPreview(shell));
  ASSERT_FALSE(EditorShellTestAccess::AnimationResetPending(shell));
  EditorShellTestAccess::SetSidebarSnapshotRefreshPending(shell, true);
  for (const double time : {0.5, 1.0, 1.5}) {
    SCOPED_TRACE(time);
    ASSERT_TRUE(document.setAnimationTime(time));
    window.beginFrame();
    const auto wakeSerial = window.wakeEventLoopRequestSerialForTesting();
    EditorShellTestAccess::RenderSidebars(shell);
    EXPECT_EQ(window.wakeEventLoopRequestSerialForTesting(), wakeSerial);
    EXPECT_EQ(EditorShellTestAccess::LayerThumbnailCacheInspections(shell), inspections);
    EXPECT_EQ(EditorShellTestAccess::LayerThumbnailRefreshCount(shell), refreshCount);
    EXPECT_EQ(EditorShellTestAccess::LayerThumbnailRenderAttempts(shell), renderAttempts);
    EXPECT_TRUE(EditorShellTestAccess::SidebarSnapshotRefreshPending(shell));
    window.endFrame();
  }

  EditorShellTestAccess::SetAnimationPreview(shell, false);
  ASSERT_TRUE(EditorShellTestAccess::AnimationResetPending(shell));
  window.beginFrame();
  const auto resetWakeSerial = window.wakeEventLoopRequestSerialForTesting();
  EditorShellTestAccess::RenderSidebars(shell);
  EXPECT_EQ(window.wakeEventLoopRequestSerialForTesting(), resetWakeSerial);
  EXPECT_EQ(EditorShellTestAccess::LayerThumbnailCacheInspections(shell), inspections);
  EXPECT_EQ(EditorShellTestAccess::LayerThumbnailRefreshCount(shell), refreshCount);
  EXPECT_EQ(EditorShellTestAccess::LayerThumbnailRenderAttempts(shell), renderAttempts);
  window.endFrame();
  EditorShellTestAccess::AdvanceAnimationPreview(shell, 11.0);
  ASSERT_FALSE(EditorShellTestAccess::AnimationResetPending(shell));
  EXPECT_DOUBLE_EQ(document.document().currentTime(), 0.0);
  window.beginFrame();
  EditorShellTestAccess::RenderSidebars(shell);
  EXPECT_GT(EditorShellTestAccess::LayerThumbnailCacheInspections(shell), inspections);
  EXPECT_GT(EditorShellTestAccess::LayerThumbnailRefreshCount(shell), refreshCount);
  window.endFrame();
  EXPECT_EQ(document.document().source(), source);
}

}  // namespace donner::editor
