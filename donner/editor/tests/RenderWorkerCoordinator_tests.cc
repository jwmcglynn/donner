#include "donner/editor/tests/RenderWorkerTestUtils.h"

namespace donner::editor {
namespace {

using svg::test::Rgba;
using ::testing::AllOf;
using ::testing::Contains;
using ::testing::DoubleNear;
using ::testing::Field;
using ::testing::Gt;
using ::testing::ResultOf;
using tests::PollForResult;
using tests::PollUntil;
using tests::WaitForIdle;
using tests::WaitForNoRenderInFlight;
using tests::WaitUntil;

// RenderCoordinator teardown must join the async worker before destroying the
// renderer referenced by that worker's compositor. This posts a render and
// destroys the coordinator before it settles, matching editor-close timing.
#if DONNER_THREADING_ENABLED
TEST(RenderCoordinatorTest, TearingDownWithInFlightRenderDoesNotCrashOnExit) {
  svg::SVGDocument document = svg::instantiateSubtree(R"svg(
    <defs>
      <filter id="blur"><feGaussianBlur in="SourceGraphic" stdDeviation="8"/></filter>
    </defs>
    <rect width="400" height="400" fill="#0d0f1d"/>
    <g filter="url(#blur)">
      <rect x="20" y="20" width="200" height="200" fill="#ffe54a"/>
      <rect x="80" y="80" width="200" height="200" fill="#ff4a54"/>
      <rect x="140" y="140" width="200" height="200" fill="#4aff54"/>
    </g>
  )svg");
  document.setCanvasSize(400, 400);

  auto coordinator = std::make_unique<RenderCoordinator>();

  // Hold the dequeued render in a delay that only cancellation ends, so teardown always meets a
  // render the worker owns and has not finished, however fast the host.
  coordinator->renderWorker().setReplayRenderDelayForTesting(tests::kUnelapsedDelay);
  RenderRequest request(coordinator->renderer(), document);
  request.version = 1;
  request.documentGeneration = 1;
  coordinator->renderWorker().requestRender(request);

  ASSERT_TRUE(WaitUntil([&] {
    return coordinator->renderWorker().hasRenderInFlightForTesting() &&
           !coordinator->renderWorker().hasPendingRenderForTesting();
  })) << "the worker never took the render";

  // Reaching the end of this test without a crash is the assertion.
  coordinator.reset();
}

#endif  // DONNER_THREADING_ENABLED

TEST(RenderCoordinatorTest, DisplayNoneSelectionSuppressesPromotedTilePresentation) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 64 64">
      <rect id="target" x="8" y="8" width="16" height="16" fill="red"/>
    </svg>
  )svg"));

  auto target = app.document().document().querySelector("#target");
  ASSERT_TRUE(target.has_value());
  app.setSelection(*target);

  RenderCoordinator coordinator;
  EXPECT_TRUE(coordinator.suppressedCompositedLayerEntity(app) == entt::null);

  target->setStyle("display:none");

  EXPECT_EQ(coordinator.suppressedCompositedLayerEntity(app), target->entity())
      << "The live DOM has hidden the selected element, so stale promoted-layer pixels should not "
         "be drawn even while selection chrome remains visible.";
}

// A frame the worker renders nothing for leaves the presented frame on screen: the displayed
// version stays on the frame the pixels belong to, and the failing request is not re-posted on
// every idle frame. Once the renderer produces tiles again, the owed version presents.
TEST(RenderCoordinatorTest, NothingToPresentKeepsThePresentedFrameUntilARenderPresents) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 64 64">
      <rect width="64" height="64" fill="white"/>
      <rect id="target" x="8" y="8" width="24" height="24" fill="blue"/>
    </svg>
  )svg"));
  ViewportState viewport;
  viewport.paneSize = Vector2d(128.0, 128.0);
  viewport.documentViewBox = Box2d::FromXYWH(0.0, 0.0, 64.0, 64.0);
  viewport.devicePixelRatio = 1.0;
  viewport.resetTo100Percent();

  SelectTool selectTool;
  GlTextureCache textures;
  RenderCoordinator coordinator;
  if (!coordinator.renderer().requiresTextureSnapshotPresentation()) {
    GTEST_SKIP() << "Geode-only presentation regression: TinySkia test path lacks a GL context "
                    "for composited texture upload.";
  }
  RenderCoordinatorTestAccess::useFakeSchedulingClock(coordinator);
  const auto runFrame = [&] {
    if (coordinator.renderWorker().isBusy()) {
      EXPECT_TRUE(DrainCoordinator(coordinator, app, viewport, textures))
          << "the worker never finished its render";
    }
    return coordinator.maybeRequestRender(app, selectTool, viewport, &textures);
  };
  const auto presentCurrentVersion = [&] {
    for (int frame = 0; frame < 20 && coordinator.displayedDocVersionForDiagnostics() !=
                                          app.document().currentFrameVersion();
         ++frame) {
      runFrame();
    }
    return coordinator.displayedDocVersionForDiagnostics();
  };

  const std::uint64_t presentedVersion = presentCurrentVersion();
  ASSERT_EQ(presentedVersion, app.document().currentFrameVersion());

  auto target = app.document().document().querySelector("#target");
  ASSERT_TRUE(target.has_value());
  app.applyMutation(EditorCommand::SetAttributeCommand(*target, "fill", "green"));
  ASSERT_TRUE(app.flushFrame());
  const std::uint64_t editedVersion = app.document().currentFrameVersion();
  ASSERT_GT(editedVersion, presentedVersion);

  coordinator.renderWorker().setWithholdCompositorTilesForTesting(true);
  int posted = 0;
  for (int frame = 0; frame < 10; ++frame) {
    if (runFrame()) {
      ++posted;
    }
  }
  EXPECT_THAT(posted, ::testing::AllOf(::testing::Ge(1), ::testing::Le(2)))
      << "ten idle frames of a render that keeps producing nothing to present";
  EXPECT_EQ(posted, 1) << "the first retry waits for its delay";
  EXPECT_EQ(coordinator.displayedDocVersionForDiagnostics(), presentedVersion)
      << "the presented frame stays until a render presents";
  EXPECT_EQ(coordinator.nothingToPresentResultTotalForDiagnostics(), 1u);

  coordinator.renderWorker().setWithholdCompositorTilesForTesting(false);
  RenderCoordinatorTestAccess::advanceFakeSchedulingClock(
      NothingToPresentRetry::kRetryDelays.front());
  EXPECT_EQ(presentCurrentVersion(), editedVersion)
      << "once the renderer produces tiles again, the owed version presents";
}

#if DONNER_THREADING_ENABLED
TEST(RenderCoordinatorTest, DeferredRenderDemandWakesAfterSpeculativeWarmup) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 64 64">
      <rect id="target" x="8" y="8" width="24" height="24" fill="blue"/>
    </svg>
  )svg"));
  app.setSelection(*app.document().document().querySelector("#target"));
  ViewportState viewport;
  viewport.paneSize = Vector2d(128.0, 128.0);
  viewport.documentViewBox = Box2d::FromXYWH(0.0, 0.0, 64.0, 64.0);
  viewport.resetTo100Percent();
  SelectTool selectTool;
  std::atomic<int> wakes = 0;
  RenderCoordinator coordinator;
  coordinator.renderWorker().setWakeCallback([&] { ++wakes; });
  coordinator.renderWorker().stageCompositorWarmupForTesting(/*pending=*/false, /*active=*/true);

  EXPECT_FALSE(coordinator.maybeRequestRender(app, selectTool, viewport));
  EXPECT_EQ(wakes.load(), 0);
  coordinator.renderWorker().completeCompositorWarmupForTesting();
  EXPECT_EQ(wakes.load(), 1)
      << "A render deferred behind speculative warmup needs a retry even without a zoom deadline.";
}

#endif  // DONNER_THREADING_ENABLED

TEST(RenderCoordinatorTest, StableSelectedFullDocumentPrewarmStaysIdle) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 892 512">
      <rect id="background" width="892" height="512" fill="#10131b"/>
      <path id="target" d="M 120 80 C 780 20 60 490 760 430 Z" fill="#4fd1c5"/>
    </svg>
  )svg"));
  auto target = app.document().document().querySelector("#target");
  ASSERT_TRUE(target.has_value());
  app.setSelection(*target);

  ViewportState viewport;
  viewport.paneSize = Vector2d(1148.0, 876.0);
  viewport.documentViewBox = Box2d::FromXYWH(0.0, 0.0, 892.0, 512.0);
  viewport.devicePixelRatio = 2.0;
  viewport.resetTo100Percent();
  ASSERT_FALSE(viewport.rasterViewport().viewportBounded);
  ASSERT_FALSE(viewport.selectedPrewarmRasterViewport().viewportBounded)
      << "Selected-layer overdraw must not turn a full-document presentation into a bounded "
         "result that pollRenderResult will reject";

  SelectTool selectTool;
  GlTextureCache textures;
  RenderCoordinator coordinator;
  if (!coordinator.renderer().requiresTextureSnapshotPresentation()) {
    GTEST_SKIP() << "Geode-only presentation regression: TinySkia test path lacks a GL context "
                    "for composited texture upload.";
  }
  RenderCoordinatorTestAccess::useFakeSchedulingClock(coordinator);

  const auto waitForCoordinator = [&]() {
    return DrainCoordinator(coordinator, app, viewport, textures);
  };

  coordinator.maybeRequestRender(app, selectTool, viewport, &textures);
  ASSERT_TRUE(waitForCoordinator());
  ASSERT_TRUE(coordinator.compositedPresentation().hasCachedTexturesForEntity(target->entity()));
  // Let the raster-settle window elapse on the fake clock, whatever the first render cost, and let
  // the one render a settled viewport is owed finish. The idle frames below then run against a
  // settled, stable viewport.
  RenderCoordinatorTestAccess::advanceFakeSchedulingClock(
      RenderCoordinatorTestAccess::kCanvasSizeCommitDelay);
  coordinator.maybeRequestRender(app, selectTool, viewport, &textures);
  ASSERT_TRUE(waitForCoordinator());

  for (int idleFrame = 0; idleFrame < 3; ++idleFrame) {
    coordinator.maybeRequestRender(app, selectTool, viewport, &textures);
    EXPECT_FALSE(coordinator.renderWorker().isBusy())
        << "A stable selected viewport must not post another worker update on idle frame "
        << idleFrame;
  }
}

TEST(RenderCoordinatorTest, BufferedSelectionPressAndReleaseKeepResolvedLayout) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <rect id="target" x="40" y="40" width="20" height="20" fill="red"/>
    </svg>
  )svg"));
  app.setSelection(*app.document().document().querySelector("#target"));
  ViewportState viewport;
  viewport.paneSize = Vector2d(200, 120);
  viewport.documentViewBox = Box2d::FromXYWH(0, 0, 100, 100);
  viewport.devicePixelRatio = 2;
  viewport.resetTo100Percent();
  SelectTool selectTool;
  GlTextureCache textures;
  RenderCoordinator coordinator;
  if (!coordinator.renderer().requiresTextureSnapshotPresentation()) {
    GTEST_SKIP() << "Geode-only presentation regression requires retained texture upload.";
  }
  RenderCoordinatorTestAccess::useFakeSchedulingClock(coordinator);
  const auto request = [&](bool pendingPress) {
    return coordinator.maybeRequestRender(app, selectTool, viewport, &textures, false,
                                          SelectionChromeDetail::Full, pendingPress);
  };
  // Buffered input still allows preparation that does not resize the existing document canvas.
  ASSERT_TRUE(request(true));
  ASSERT_TRUE(DrainCoordinator(coordinator, app, viewport, textures));
  const auto canvas = app.document().document().canvasSize();
  ASSERT_NE(canvas, Vector2i::Zero());
  const auto commits = coordinator.documentCanvasCommitTotal();
  viewport.zoomAround(6, viewport.paneCenter());
  request(true);
  ASSERT_TRUE(DrainCoordinator(coordinator, app, viewport, textures));
  RenderCoordinatorTestAccess::advanceFakeSchedulingClock(
      RenderCoordinatorTestAccess::kCanvasSizeCommitDelay);
  ASSERT_FALSE(selectTool.activeDragPreview().has_value());
  request(true);
  EXPECT_EQ(app.document().document().canvasSize(), canvas);
  EXPECT_EQ(coordinator.documentCanvasCommitTotal(), commits)
      << "A buffered selection press must protect retained tiles before a drag preview exists.";
  ASSERT_TRUE(DrainCoordinator(coordinator, app, viewport, textures));
  EXPECT_EQ(coordinator.nextViewportSettleWakeSeconds(), std::nullopt);
  request(false);
  ASSERT_TRUE(DrainCoordinator(coordinator, app, viewport, textures));
  EXPECT_EQ(coordinator.documentCanvasCommitTotal(), commits);
  EXPECT_EQ(app.document().document().canvasSize(), canvas);
}

TEST(RenderCoordinatorTest, CameraChangesPreserveResolvedSvgLayout) {
  const std::array<std::string_view, 7> sources = {
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="300" height="150" viewBox="10 20 100 50"><rect id="target" x="20" y="30" width="30" height="20"/></svg>)svg",
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="300" height="150" viewBox="0 0 100 100"><rect id="target" x="10%" y="10%" width="50%" height="50%"/></svg>)svg",
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="300" height="150" viewBox="0 0 100 100" preserveAspectRatio="none"><rect id="target" x="10%" y="10%" width="50%" height="50%"/></svg>)svg",
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="300" height="150"><rect id="target" x="10%" y="10%" width="50%" height="50%"/></svg>)svg",
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="300" height="150"><svg x="10%" width="70%" height="80%" viewBox="0 0 100 100"><rect id="target" x="10%" y="10%" width="50%" height="50%"/></svg></svg>)svg",
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="300" height="150" viewBox="0 0 100 100"><path id="target" d="M20 20L70 70" stroke="red" stroke-width="8" vector-effect="non-scaling-stroke"/></svg>)svg",
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="300" height="150" viewBox="0 0 100 100"><defs><filter id="blur"><feGaussianBlur stdDeviation="3"/></filter></defs><rect id="target" x="20" y="20" width="40" height="40" filter="url(#blur)"/></svg>)svg",
  };
  for (const auto source : sources) {
    SCOPED_TRACE(source);
    EditorApp app;
    ASSERT_TRUE(app.loadFromString(source));
    const auto target = app.document().document().querySelector("#target");
    ASSERT_TRUE(target.has_value());
    app.setSelection(*target);
    const auto resolvedCanvas = app.document().document().canvasSize();
    const auto revision = app.document().document().handle()->revision();
    ViewportState viewport;
    viewport.paneSize = Vector2d(400, 240);
    viewport.documentViewBox = app.document().document().svgElement().viewBox().value_or(
        Box2d::FromXYWH(0, 0, resolvedCanvas.x, resolvedCanvas.y));
    viewport.resetTo100Percent();
    SelectTool tool;
    GlTextureCache textures;
    RenderCoordinator coordinator;
    if (!coordinator.renderer().requiresTextureSnapshotPresentation()) {
      GTEST_SKIP() << "Requires retained texture presentation";
    }
    RenderCoordinatorTestAccess::useFakeSchedulingClock(coordinator);
    const auto render = [&] {
      RenderCoordinatorTestAccess::makeRasterViewportSettled(coordinator);
      coordinator.maybeRequestRender(app, tool, viewport, &textures);
      const bool drained = DrainCoordinator(coordinator, app, viewport, textures);
      RenderCoordinatorTestAccess::advanceFakeSchedulingClock(
          RenderCoordinatorTestAccess::kCanvasSizeCommitDelay);
      return drained;
    };
    ASSERT_TRUE(render());
    ASSERT_TRUE(render());
    ASSERT_TRUE(textures.presentationResources());
    const auto original = textures.presentationResources()->capture();
    ASSERT_TRUE(original);
    const Entity entity = target->entity();
    const auto originalPose = original->pose(entity);
    ASSERT_TRUE(originalPose);
    const auto originalPaint = original->paintBounds(entity);
    for (const auto camera : {Vector2d(2.17, 2), Vector2d(6, 1), Vector2d(0.75, 2)}) {
      viewport.zoomAround(camera.x, viewport.paneCenter());
      viewport.devicePixelRatio = camera.y;
      ASSERT_TRUE(render());
      ASSERT_TRUE(render());
      EXPECT_EQ(app.document().document().canvasSize(), resolvedCanvas);
      EXPECT_EQ(app.document().document().handle()->revision(), revision);
      EXPECT_EQ(coordinator.documentCanvasCommitTotal(), 0u);
      const auto capture = textures.presentationResources()->capture();
      ASSERT_TRUE(capture);
      EXPECT_EQ(capture->canvasSize(), resolvedCanvas);
      EXPECT_NE(capture->identity().captureId, original->identity().captureId);
      const auto coverage = textures.coverageDiagnostics();
      ASSERT_GT(coverage.activeRasterDocumentRect.size().x, 0.0);
      EXPECT_NEAR(coverage.activeOutputSizePx.x / coverage.activeRasterDocumentRect.size().x,
                  viewport.devicePixelsPerDocUnit(), 1e-6);
      EXPECT_TRUE(capture->identity().sameContent(original->identity()));
      const auto pose = capture->pose(entity);
      ASSERT_TRUE(pose);
      EXPECT_TRUE(
          SamePresentationTransform(pose->documentFromElement, originalPose->documentFromElement));
      EXPECT_EQ(capture->paintBounds(entity), originalPaint);
    }
    app.applyMutation(
        EditorCommand::SetAttributeCommand(app.document().document().svgElement(), "width", "450"));
    ASSERT_TRUE(app.flushFrame());
    const auto editedCanvas = app.document().document().canvasSize();
    ASSERT_NE(editedCanvas, resolvedCanvas);
    {
      const auto access = app.document().document().readAccess();
      viewport.documentViewBox = app.document().document().svgElement().viewBox().value_or(
          Box2d::FromXYWH(0, 0, editedCanvas.x, editedCanvas.y));
    }
    ASSERT_TRUE(render());
    ASSERT_TRUE(render());
    const auto editedCapture = textures.presentationResources()->capture();
    ASSERT_TRUE(editedCapture);
    EXPECT_EQ(editedCapture->canvasSize(), editedCanvas);
    EXPECT_EQ(editedCapture->identity().version, app.document().currentFrameVersion());
    EXPECT_FALSE(editedCapture->identity().sameContent(original->identity()));
  }
}

TEST(RenderCoordinatorTest, ContinuousSelectedZoomDefersViewportPrewarmUntilStable) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <rect id="target" x="40" y="40" width="20" height="20" fill="red"/>
    </svg>
  )svg"));
  auto target = app.document().document().querySelector("#target");
  ASSERT_TRUE(target.has_value());
  app.setSelection(*target);

  ViewportState viewport;
  viewport.paneSize = Vector2d(200.0, 120.0);
  viewport.documentViewBox = Box2d::FromXYWH(0.0, 0.0, 100.0, 100.0);
  viewport.devicePixelRatio = 2.0;
  viewport.resetTo100Percent();

  SelectTool selectTool;
  GlTextureCache textures;
  RenderCoordinator coordinator;
  if (!coordinator.renderer().requiresTextureSnapshotPresentation()) {
    GTEST_SKIP() << "Geode-only presentation regression: TinySkia test path lacks a GL context "
                    "for composited texture upload.";
  }
  RenderCoordinatorTestAccess::useFakeSchedulingClock(coordinator);
  coordinator.renderWorker().setReplayRenderDelayForTesting(std::chrono::milliseconds(50));

  const auto waitForCoordinator = [&]() {
    return DrainCoordinator(coordinator, app, viewport, textures);
  };

  coordinator.maybeRequestRender(app, selectTool, viewport, &textures);
  ASSERT_TRUE(waitForCoordinator());
  ASSERT_TRUE(coordinator.compositedPresentation().hasCachedTextures());
  const Vector2i warmCanvasSize = app.document().document().canvasSize();
  ASSERT_NE(warmCanvasSize, Vector2i::Zero());

  viewport.zoomAround(6.0, viewport.paneCenter());
  coordinator.maybeRequestRender(app, selectTool, viewport, &textures);

  EXPECT_FALSE(coordinator.renderWorker().isBusy())
      << "A selected zoom step should keep presenting cached textures and defer the crisp prewarm.";
  EXPECT_EQ(app.document().document().canvasSize(), warmCanvasSize)
      << "Continuous zoom should debounce SVGDocument::setCanvasSize instead of invalidating the "
         "render tree immediately.";
  EXPECT_TRUE(coordinator.hasPendingViewportSettle());
  const auto settleWake = coordinator.nextViewportSettleWakeSeconds();
  ASSERT_TRUE(settleWake.has_value())
      << "An idle host needs a deadline to finish the deferred zoom without another input event.";
  EXPECT_GT(*settleWake, 0.0f);
  EXPECT_LE(
      *settleWake,
      std::chrono::duration<float>(RenderCoordinatorTestAccess::kCanvasSizeCommitDelay).count());

  RenderCoordinatorTestAccess::advanceFakeSchedulingClock(
      RenderCoordinatorTestAccess::kCanvasSizeCommitDelay);
  EXPECT_TRUE(coordinator.hasPendingViewportSettle());
  EXPECT_THAT(coordinator.nextViewportSettleWakeSeconds(), testing::Optional(testing::Eq(0.0f)));
  coordinator.maybeRequestRender(app, selectTool, viewport, &textures);
  EXPECT_TRUE(coordinator.renderWorker().isBusy())
      << "Once the viewport has settled, the coordinator should request one crisp selected "
         "prewarm.";
  EXPECT_TRUE(waitForCoordinator());
  EXPECT_FALSE(RenderCoordinatorTestAccess::lastPostedAttempt(coordinator)->overviewInfillOnly)
      << "Camera-only settling reuses the existing scene overview.";
  ASSERT_TRUE(textures.presentationResources()->capture()->identity().sameScene(
      textures.presentationResources()->overviewCapture()->identity()));
  EXPECT_FALSE(coordinator.nextViewportSettleWakeSeconds().has_value());
  EXPECT_FALSE(coordinator.hasPendingViewportSettle());
  const Vector2i visibleCanvas = viewport.rasterViewport().outputSizePx;
  const Vector2i paddedCanvas = viewport.selectedPrewarmRasterViewport().outputSizePx;
  ASSERT_NE(visibleCanvas, paddedCanvas)
      << "The test must exercise a selected prewarm larger than the visible raster";
  ASSERT_FALSE(textures.tiles().empty());
  for (const GlTextureCache::TileView& tile : textures.tiles()) {
    EXPECT_EQ(tile.rasterCanvasSize, visibleCanvas)
        << "A selected zoom must keep the complete visible raster instead of rebuilding the "
           "scene for a much larger padded prewarm.";
  }
}

TEST(RenderCoordinatorTest,
     ContinuousSelectedZoomCancelsInFlightSelectionPrewarmAfterInitialCache) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <rect id="target" x="40" y="40" width="20" height="20" fill="red"/>
    </svg>
  )svg"));
  auto target = app.document().document().querySelector("#target");
  ASSERT_TRUE(target.has_value());

  ViewportState viewport;
  viewport.paneSize = Vector2d(200.0, 120.0);
  viewport.documentViewBox = Box2d::FromXYWH(0.0, 0.0, 100.0, 100.0);
  viewport.devicePixelRatio = 2.0;
  viewport.resetTo100Percent();

  SelectTool selectTool;
  GlTextureCache textures;
  RenderCoordinator coordinator;
  if (!coordinator.renderer().requiresTextureSnapshotPresentation()) {
    GTEST_SKIP() << "Geode-only presentation regression: TinySkia test path lacks a GL context "
                    "for composited texture upload.";
  }
  RenderCoordinatorTestAccess::useFakeSchedulingClock(coordinator);

  const auto waitForCoordinator = [&]() {
    return DrainCoordinator(coordinator, app, viewport, textures);
  };

  coordinator.maybeRequestRender(app, selectTool, viewport);
  ASSERT_TRUE(waitForCoordinator());
  ASSERT_TRUE(coordinator.compositedPresentation().diagnostics().hasCachedTextures);
  ASSERT_NE(coordinator.compositedPresentation().diagnostics().cachedEntity, target->entity());
  const std::uint64_t displayedVersion = coordinator.displayedDocVersion();
  ASSERT_EQ(displayedVersion, app.document().currentFrameVersion());

  RenderCoordinatorTestAccess::advanceFakeSchedulingClock(
      RenderCoordinatorTestAccess::kCanvasSizeCommitDelay);
  app.setSelection(*target);
  // The prewarm waits at the replay document hold, which only cancellation ends, so the zoom below
  // always finds it in flight and the worker can go idle only by cancelling it.
  coordinator.renderWorker().setReplayDocumentAccessBlockedForTesting(true);
  coordinator.maybeRequestRender(app, selectTool, viewport);
  ASSERT_TRUE(coordinator.renderWorker().isBusy())
      << "Selection should start a selected-layer prewarm after the initial cache exists.";

  viewport.zoomAround(6.0, viewport.paneCenter());
  coordinator.maybeRequestRender(app, selectTool, viewport);

  EXPECT_TRUE(WaitForIdle(coordinator.renderWorker()))
      << "The first zoom step must cancel a stale in-flight selected prewarm instead of letting it "
         "finish over the next few frames.";
  EXPECT_FALSE(coordinator.renderWorker().pollResult().has_value())
      << "Cancelled selected prewarm should not publish stale selected-viewport tiles.";
  EXPECT_EQ(coordinator.displayedDocVersion(), displayedVersion)
      << "Zoom cancellation should keep presenting the previously displayed full-frame content.";
}

TEST(RenderCoordinatorTest, ViewportBoundedSelectionRequestsOverviewBeforeActivePrewarm) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <rect id="target" x="20" y="20" width="60" height="60" fill="red"/>
    </svg>
  )svg"));
  auto target = app.document().document().querySelector("#target");
  ASSERT_TRUE(target.has_value());
  app.setSelection(*target);

  ViewportState viewport;
  viewport.paneSize = Vector2d(200.0, 120.0);
  viewport.documentViewBox = Box2d::FromXYWH(0.0, 0.0, 100.0, 100.0);
  viewport.devicePixelRatio = 2.0;
  viewport.resetTo100Percent();
  viewport.zoomAround(32.0, viewport.paneCenter());
  ASSERT_TRUE(viewport.rasterViewport().viewportBounded);

  SelectTool selectTool;
  GlTextureCache textures;
  RenderCoordinator coordinator;
  if (!coordinator.renderer().requiresTextureSnapshotPresentation()) {
    GTEST_SKIP() << "Geode-only presentation regression: TinySkia test path lacks a GL context "
                    "for composited texture upload.";
  }
  RenderCoordinatorTestAccess::useFakeSchedulingClock(coordinator);

  const auto waitForCoordinator = [&]() {
    return DrainCoordinator(coordinator, app, viewport, textures);
  };

  coordinator.maybeRequestRender(app, selectTool, viewport, &textures);
  ASSERT_TRUE(waitForCoordinator());
  EXPECT_TRUE(textures.tiles().empty())
      << "The first high-zoom selected render should not publish a bounded active tile without "
         "overview infill.";
  ASSERT_FALSE(textures.overviewTiles().empty());
  EXPECT_TRUE(textures.coverageDiagnostics().overviewInfillAvailable);
  EXPECT_EQ(coordinator.displayedDocVersion(), app.document().currentFrameVersion());

  RenderCoordinatorTestAccess::advanceFakeSchedulingClock(
      RenderCoordinatorTestAccess::kCanvasSizeCommitDelay);
  coordinator.maybeRequestRender(app, selectTool, viewport, &textures);
  ASSERT_TRUE(coordinator.renderWorker().isBusy());
  ASSERT_TRUE(waitForCoordinator());
  EXPECT_FALSE(RenderCoordinatorTestAccess::lastPostedAttempt(coordinator)->overviewInfillOnly)
      << "The resolved layout is unchanged, so the first overview stays valid.";
  ASSERT_TRUE(textures.presentationResources()->capture()->identity().sameScene(
      textures.presentationResources()->overviewCapture()->identity()));
  const auto posted = RenderCoordinatorTestAccess::lastPostedAttempt(coordinator);
  ASSERT_TRUE(posted.has_value());
  const auto cached = coordinator.compositedPresentation().diagnostics();
  const auto frameStats = coordinator.renderWorker().compositorRenderFrameStats();
  EXPECT_EQ(frameStats.textureAllocationFailureCount, 0)
      << "Oversized selected geometry should fall back before attempting a rejected tile";
  EXPECT_FALSE(textures.tiles().empty())
      << "selected bounded render must publish active tiles: metadata misses="
      << textures.metadataOnlyMissCount() << " overview tiles=" << textures.overviewTiles().size()
      << " active raster=" << viewport.rasterViewport().outputSizePx
      << " selected prewarm=" << viewport.selectedPrewarmRasterViewport().outputSizePx
      << " posted overview=" << posted->overviewInfillOnly
      << " posted raster=" << posted->rasterViewport.outputSizePx
      << " posted selected=" << static_cast<unsigned>(posted->selectedEntity)
      << " cached entity=" << static_cast<unsigned>(cached.cachedEntity)
      << " cached version=" << cached.cachedVersion
      << " alloc failures=" << frameStats.textureAllocationFailureCount;
  EXPECT_FALSE(textures.overviewTiles().empty())
      << "Publishing the crisp bounded selected prewarm must preserve the overview fallback.";
  for (int idleFrame = 0; idleFrame < 4; ++idleFrame) {
    EXPECT_FALSE(coordinator.maybeRequestRender(app, selectTool, viewport, &textures))
        << "An unavailable selected tile must not launch the same prewarm on every idle frame "
        << idleFrame;
    EXPECT_FALSE(coordinator.renderWorker().isBusy());
  }
}

TEST(RenderCoordinatorTest, PresentationRefreshResendsRejectedRetainedTilePixels) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <g opacity="0.5"><rect x="20" y="20" width="60" height="60" fill="blue"/></g>
    </svg>
  )svg"));
  ViewportState viewport;
  viewport.paneSize = Vector2d(200.0, 120.0);
  viewport.documentViewBox = Box2d::FromXYWH(0.0, 0.0, 100.0, 100.0);
  viewport.resetTo100Percent();
  ASSERT_FALSE(viewport.rasterViewport().viewportBounded);
  SelectTool selectTool;
  GlTextureCache textures;
  RenderCoordinator coordinator;
  if (!coordinator.renderer().requiresTextureSnapshotPresentation()) {
    GTEST_SKIP() << "Requires native texture presentation";
  }
  const auto drain = [&]() { return DrainCoordinator(coordinator, app, viewport, textures); };
  ASSERT_TRUE(coordinator.maybeRequestRender(app, selectTool, viewport, &textures));
  coordinator.requestPresentationRefresh();
  ASSERT_TRUE(drain());
  EXPECT_THAT(textures.tiles(), testing::IsEmpty());
  ASSERT_TRUE(coordinator.maybeRequestRender(app, selectTool, viewport, &textures));
  ASSERT_TRUE(drain());
  EXPECT_EQ(textures.metadataOnlyMissCount(), 0u);
  ASSERT_THAT(textures.tiles(), testing::Not(testing::IsEmpty()));
  for (const auto& tile : textures.tiles()) {
    SCOPED_TRACE(tile.id);
    EXPECT_NE(tile.textureSnapshot, nullptr);
  }
  EXPECT_EQ(coordinator.displayedDocVersion(), app.document().currentFrameVersion());
}

TEST(RenderCoordinatorTest, PresentationRefreshRejectsPriorOverviewAndDetailedResults) {
  for (std::string_view phase : {"staged", "pending_overview", "pending_detail"}) {
    SCOPED_TRACE(phase);
    EditorApp app;
    ASSERT_TRUE(app.loadFromString(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
        <rect id="target" x="20" y="20" width="60" height="60" fill="white"/>
      </svg>
    )svg"));
    const auto target = app.document().document().querySelector("#target");
    ASSERT_THAT(target, testing::Optional(testing::_));
    app.setSelection(*target);
    ViewportState viewport;
    viewport.paneSize = Vector2d(200.0, 120.0);
    viewport.documentViewBox = Box2d::FromXYWH(0.0, 0.0, 100.0, 100.0);
    viewport.devicePixelRatio = 2.0;
    viewport.resetTo100Percent();
    viewport.zoomAround(32.0, viewport.paneCenter());
    ASSERT_TRUE(viewport.rasterViewport().viewportBounded);
    // Settle the canvas first so no render in the case becomes a canvas-commit overview infill.
    const Vector2i semanticCanvas = viewport.rasterViewport().semanticCanvasSizePx;
    app.document().document().setCanvasSize(semanticCanvas.x, semanticCanvas.y);
    SelectTool selectTool;
    GlTextureCache textures;
    RenderCoordinator coordinator;
    if (!coordinator.renderer().requiresTextureSnapshotPresentation()) {
      GTEST_SKIP() << "Requires native texture presentation";
    }
    const auto drain = [&]() { return DrainCoordinator(coordinator, app, viewport, textures); };
    const auto render = [&]() {
      return coordinator.maybeRequestRender(app, selectTool, viewport, &textures) && drain();
    };
    ASSERT_TRUE(render());
    // Land any pending canvas commit on the settled render, not wherever render timing puts it.
    RenderCoordinatorTestAccess::makeCanvasCommitDue(coordinator);
    RenderCoordinatorTestAccess::makeRasterViewportSettled(coordinator);
    ASSERT_TRUE(render());
    ASSERT_THAT(textures.tiles(), testing::Not(testing::IsEmpty()))
        << "The settled render must leave detailed tiles beside the overview; "
        << RenderCoordinatorTestAccess::overviewScheduleState(coordinator, app, viewport);
    const auto oldVersion = coordinator.displayedDocVersion();
    ASSERT_THAT(textures.overviewTiles(), testing::Not(testing::IsEmpty()));
    const auto oldOverviewGeneration = textures.overviewTiles().front().generation;
    ASSERT_TRUE(app.setStylePropertyOnSelection("fill", "gold"));
    ASSERT_TRUE(app.flushFrame());
    coordinator.invalidatePresentationAfterDocumentFlush(app, app.document().lastFlushResult());
    if (phase != "pending_overview") {
      ASSERT_TRUE(render());
    }
    if (phase != "staged") {
      ASSERT_TRUE(coordinator.maybeRequestRender(app, selectTool, viewport, &textures));
    }
    coordinator.requestPresentationRefresh();
    ASSERT_TRUE(drain());
    EXPECT_EQ(coordinator.displayedDocVersion(), oldVersion);
    EXPECT_EQ(textures.overviewTiles().front().generation, oldOverviewGeneration);
    ASSERT_TRUE(render());
    EXPECT_TRUE(RenderCoordinatorTestAccess::lastPostedAttempt(coordinator)->overviewInfillOnly)
        << "The refreshed renderer must regenerate the overview, including after an old result "
           "lands";
    ASSERT_TRUE(render());
    EXPECT_EQ(coordinator.displayedDocVersion(), app.document().currentFrameVersion());
  }
}

TEST(RenderCoordinatorTest, ZoomedPaintUsesCompletedOverviewWhenDetailedRenderFails) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <path id="target" d="M 20 20 L 80 20 L 50 80 Z" fill="white" stroke="black" transform="translate(3 5) rotate(15 50 50)"/>
    </svg>
  )svg"));
  const auto target = app.document().document().querySelector("#target");
  ASSERT_THAT(target, testing::Optional(testing::_));
  app.setSelection(*target);

  ViewportState viewport;
  viewport.paneSize = Vector2d(200.0, 120.0);
  viewport.documentViewBox = Box2d::FromXYWH(0.0, 0.0, 100.0, 100.0);
  viewport.devicePixelRatio = 2.0;
  viewport.resetTo100Percent();
  viewport.zoomAround(32.0, viewport.paneCenter());
  ASSERT_TRUE(viewport.rasterViewport().viewportBounded);
  const Vector2i semanticCanvas = viewport.rasterViewport().semanticCanvasSizePx;
  app.document().document().setCanvasSize(semanticCanvas.x, semanticCanvas.y);

  SelectTool selectTool;
  GlTextureCache textures;
  RenderCoordinator coordinator;
  if (!coordinator.renderer().requiresTextureSnapshotPresentation()) {
    GTEST_SKIP() << "Requires native texture presentation";
  }
  RenderCoordinatorTestAccess::useFakeSchedulingClock(coordinator);
  const auto render = [&]() {
    if (!coordinator.maybeRequestRender(app, selectTool, viewport, &textures)) {
      return false;
    }
    return DrainCoordinator(coordinator, app, viewport, textures);
  };
  ASSERT_TRUE(render());
  ASSERT_THAT(textures.overviewTiles(), testing::Not(testing::IsEmpty()));

  RenderCoordinatorTestAccess::makeRasterViewportSettled(coordinator);
  ASSERT_TRUE(render());
  ASSERT_THAT(textures.tiles(), testing::Not(testing::IsEmpty()));
  const auto oldVersion = coordinator.displayedDocVersion();
  ASSERT_TRUE(app.setStylePropertyOnSelection("fill", "#36c317"));
  ASSERT_TRUE(app.flushFrame());
  coordinator.invalidatePresentationAfterDocumentFlush(app, app.document().lastFlushResult());
  ASSERT_TRUE(render());
  ASSERT_TRUE(RenderCoordinatorTestAccess::lastPostedAttempt(coordinator)->overviewInfillOnly);
  EXPECT_EQ(coordinator.displayedDocVersion(), oldVersion);

  coordinator.renderWorker().setWithholdCompositorTilesForTesting(true);
  ASSERT_TRUE(render());
  EXPECT_EQ(coordinator.displayedDocVersion(), app.document().currentFrameVersion())
      << "A completed overview must remain usable when detailed rendering produces no pixels";
  EXPECT_FALSE(textures.activeTilesViewportBounded());
  EXPECT_GT(coordinator.nothingToPresentResultTotalForDiagnostics(), 0u);

  coordinator.renderWorker().setWithholdCompositorTilesForTesting(false);
  RenderCoordinatorTestAccess::advanceFakeSchedulingClock(
      NothingToPresentRetry::kRetryDelays.front());
  ASSERT_TRUE(render());
  EXPECT_TRUE(textures.activeTilesViewportBounded())
      << "Publishing the overview must still permit a detailed render when the worker recovers; "
      << RenderCoordinatorTestAccess::overviewScheduleState(coordinator, app, viewport);
  EXPECT_EQ(textures.metadataOnlyMissCount(), 0u);
  ASSERT_THAT(textures.tiles(), testing::Not(testing::IsEmpty()));
  for (const auto& tile : textures.tiles()) {
    SCOPED_TRACE(tile.id);
    EXPECT_NE(tile.textureSnapshot, nullptr);
  }
  EXPECT_EQ(coordinator.displayedDocVersion(), app.document().currentFrameVersion());
}

TEST(RenderCoordinatorTest, CameraSettleRetainsCurrentOverviewAndDetailedPixels) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100"><path id="target" d="M20 20 L80 20 L50 80Z" fill="white"/></svg>)svg"));
  const auto target = app.document().document().querySelector("#target");
  ASSERT_THAT(target, testing::Optional(testing::_));
  app.setSelection(*target);
  ViewportState viewport;
  viewport.paneSize = Vector2d(200, 120);
  viewport.documentViewBox = Box2d::FromXYWH(0, 0, 100, 100);
  viewport.devicePixelRatio = 2;
  viewport.resetTo100Percent();
  viewport.zoomAround(32, viewport.paneCenter());
  SelectTool selectTool;
  GlTextureCache textures;
  RenderCoordinator coordinator;
  if (!coordinator.renderer().requiresTextureSnapshotPresentation()) {
    GTEST_SKIP() << "Requires native texture presentation";
  }
  const auto render = [&] {
    if (!coordinator.maybeRequestRender(app, selectTool, viewport, &textures)) {
      return false;
    }
    return DrainCoordinator(coordinator, app, viewport, textures);
  };
  ASSERT_TRUE(render());
  RenderCoordinatorTestAccess::keepCanvasCommitPending(coordinator);
  RenderCoordinatorTestAccess::makeRasterViewportSettled(coordinator);
  ASSERT_TRUE(render());
  EXPECT_EQ(app.document().document().canvasSize(), Vector2i(100, 100));
  EXPECT_FALSE(coordinator.maybeRequestRender(app, selectTool, viewport, &textures));
  ASSERT_THAT(textures.tiles(), testing::Not(testing::IsEmpty()));
  const auto detailedGeneration = textures.tiles().front().generation;
  const auto installedOverview = RenderCoordinatorTestAccess::installedOverviewCapture(coordinator);
  ASSERT_THAT(installedOverview, testing::NotNull());
  RenderCoordinatorTestAccess::makeCanvasCommitDue(coordinator);
  EXPECT_FALSE(render()) << "Camera settling must not trigger a redundant layout/overview pass.";
  EXPECT_EQ(app.document().document().canvasSize(), Vector2i(100, 100));
  EXPECT_TRUE(textures.activeTilesViewportBounded());
  ASSERT_THAT(textures.tiles(), testing::Not(testing::IsEmpty()));
  EXPECT_EQ(textures.tiles().front().generation, detailedGeneration);
  EXPECT_EQ(RenderCoordinatorTestAccess::pendingOverviewCapture(coordinator), nullptr);
  const auto retained = RenderCoordinatorTestAccess::installedOverviewCapture(coordinator);
  ASSERT_THAT(retained, testing::NotNull());
  EXPECT_EQ(retained->identity().captureId, installedOverview->identity().captureId);
  EXPECT_FALSE(coordinator.maybeRequestRender(app, selectTool, viewport, &textures));
}

TEST(RenderCoordinatorTest, ZoomedPaintChangesRefreshOverviewAndSettle) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <path id="target" d="M 20 20 L 80 20 L 50 80 Z" fill="white" stroke="black" transform="translate(3 5) rotate(15 50 50)"/>
    </svg>
  )svg"));
  const auto target = app.document().document().querySelector("#target");
  ASSERT_THAT(target, testing::Optional(testing::_));
  app.setSelection(*target);

  ViewportState viewport;
  viewport.paneSize = Vector2d(200.0, 120.0);
  viewport.documentViewBox = Box2d::FromXYWH(0.0, 0.0, 100.0, 100.0);
  viewport.devicePixelRatio = 2.0;
  viewport.resetTo100Percent();
  viewport.zoomAround(32.0, viewport.paneCenter());
  ASSERT_TRUE(viewport.rasterViewport().viewportBounded);
  const Vector2i semanticCanvas = viewport.rasterViewport().semanticCanvasSizePx;
  app.document().document().setCanvasSize(semanticCanvas.x, semanticCanvas.y);

  SelectTool selectTool;
  GlTextureCache textures;
  RenderCoordinator coordinator;
  if (!coordinator.renderer().requiresTextureSnapshotPresentation()) {
    GTEST_SKIP() << "Requires native texture presentation";
  }
  const auto render = [&]() {
    if (!coordinator.maybeRequestRender(app, selectTool, viewport, &textures)) {
      return false;
    }
    return DrainCoordinator(coordinator, app, viewport, textures);
  };
  ASSERT_TRUE(render());
  ASSERT_THAT(textures.overviewTiles(), testing::Not(testing::IsEmpty()));

  RenderCoordinatorTestAccess::makeRasterViewportSettled(coordinator);
  ASSERT_TRUE(render());
  ASSERT_THAT(textures.tiles(), testing::Not(testing::IsEmpty()));
  const auto generations = [](const auto& tiles) {
    std::vector<std::uint64_t> result;
    for (const auto& tile : tiles) {
      result.push_back(tile.generation);
    }
    return result;
  };

  for (std::string_view property : {"fill", "stroke"}) {
    SCOPED_TRACE(property);
    const auto oldOverview = generations(textures.overviewTiles());
    const auto oldActive = generations(textures.tiles());
    const auto oldDisplayedVersion = coordinator.displayedDocVersion();
    ASSERT_TRUE(app.setStylePropertyOnSelection(property, "#f0b429"));
    ASSERT_TRUE(app.flushFrame());
    coordinator.invalidatePresentationAfterDocumentFlush(app, app.document().lastFlushResult());
    ASSERT_TRUE(render());
    const auto posted = RenderCoordinatorTestAccess::lastPostedAttempt(coordinator);
    ASSERT_THAT(posted, testing::Optional(testing::_));
    EXPECT_TRUE(posted->overviewInfillOnly)
        << "A paint edit must replace the overview retained beneath zoomed tiles";
    EXPECT_THAT(generations(textures.overviewTiles()), testing::ContainerEq(oldOverview));
    EXPECT_THAT(generations(textures.tiles()), testing::ContainerEq(oldActive));
    EXPECT_EQ(coordinator.displayedDocVersion(), oldDisplayedVersion);
    if (property == "stroke") {
      ASSERT_TRUE(app.setStylePropertyOnSelection("stroke", "#0044ff"));
      ASSERT_TRUE(app.flushFrame());
      coordinator.invalidatePresentationAfterDocumentFlush(app, app.document().lastFlushResult());
      ASSERT_TRUE(render());
      ASSERT_TRUE(RenderCoordinatorTestAccess::lastPostedAttempt(coordinator)->overviewInfillOnly);
      EXPECT_THAT(generations(textures.overviewTiles()), testing::ContainerEq(oldOverview));
      EXPECT_EQ(coordinator.displayedDocVersion(), oldDisplayedVersion);
    }
    ASSERT_TRUE(render());
    EXPECT_FALSE(RenderCoordinatorTestAccess::lastPostedAttempt(coordinator)->overviewInfillOnly);
    EXPECT_EQ(coordinator.displayedDocVersion(), app.document().currentFrameVersion());
    EXPECT_THAT(generations(textures.overviewTiles()),
                testing::Not(testing::ContainerEq(oldOverview)));
    const std::string before =
        RenderCoordinatorTestAccess::overviewScheduleState(coordinator, app, viewport);
    EXPECT_FALSE(coordinator.maybeRequestRender(app, selectTool, viewport, &textures))
        << "The refreshed overview and selected layer must settle without repeated rendering. "
           "Before: "
        << before << "; after: "
        << RenderCoordinatorTestAccess::overviewScheduleState(coordinator, app, viewport);
  }
}

TEST(RenderCoordinatorTest, TranslationReleaseAdoptsOverviewInfillOverSettledVisibleTiles) {
  EditorApp app;
  ASSERT_THAT(app.loadFromString(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <rect id="target" x="20" y="20" width="20" height="20" fill="red"/>
      <rect id="bg" x="60" y="60" width="20" height="20" fill="blue"/>
    </svg>
  )svg"),
              testing::IsTrue());
  const auto target = app.document().document().querySelector("#target");
  ASSERT_THAT(target, testing::Optional(testing::_));
  app.setSelection(*target);

  ViewportState viewport;
  viewport.paneSize = Vector2d(200.0, 120.0);
  viewport.documentViewBox = Box2d::FromXYWH(0.0, 0.0, 100.0, 100.0);
  viewport.devicePixelRatio = 2.0;
  viewport.resetTo100Percent();
  viewport.zoomAround(32.0, viewport.paneCenter());
  ASSERT_THAT(viewport.rasterViewport().viewportBounded, testing::IsTrue());
  const Vector2i semanticCanvas = viewport.rasterViewport().semanticCanvasSizePx;
  app.document().document().setCanvasSize(semanticCanvas.x, semanticCanvas.y);

  SelectTool selectTool;
  GlTextureCache textures;
  RenderCoordinator coordinator;
  if (!coordinator.renderer().requiresTextureSnapshotPresentation()) {
    GTEST_SKIP() << "Requires native texture presentation";
  }
  const auto render = [&]() {
    if (!coordinator.maybeRequestRender(app, selectTool, viewport, &textures)) {
      return false;
    }
    return DrainCoordinator(coordinator, app, viewport, textures);
  };
  ASSERT_THAT(render(), testing::IsTrue());
  ASSERT_THAT(textures.overviewTiles(), testing::Not(testing::IsEmpty()));
  RenderCoordinatorTestAccess::makeRasterViewportSettled(coordinator);
  ASSERT_THAT(render(), testing::IsTrue());
  ASSERT_THAT(textures.tiles(), testing::Not(testing::IsEmpty()));

  const Vector2d releaseDelta(19.0, 19.0);
  app.applyMutation(
      EditorCommand::SetTransformCommand(*target, Transform2d::Translate(releaseDelta)));
  ASSERT_THAT(app.flushFrame(), testing::IsTrue());
  const auto releasedVersion = app.document().currentFrameVersion();
  coordinator.compositedPresentation().beginSettling(
      SelectTool::ActiveDragPreview{
          .entity = target->entity(),
          .translation = releaseDelta,
          .documentFromCachedDocument = Transform2d::Translate(releaseDelta),
          .dragGeneration = 1,
      },
      releasedVersion);

  ASSERT_THAT(render(), testing::IsTrue());
  const auto settledAttempt = RenderCoordinatorTestAccess::lastPostedAttempt(coordinator);
  ASSERT_THAT(settledAttempt, testing::Optional(testing::_));
  EXPECT_THAT(settledAttempt->overviewInfillOnly, testing::IsFalse());
  EXPECT_EQ(coordinator.displayedDocVersion(), releasedVersion);

  ASSERT_THAT(render(), testing::IsTrue());
  const auto overviewAttempt = RenderCoordinatorTestAccess::lastPostedAttempt(coordinator);
  ASSERT_THAT(overviewAttempt, testing::Optional(testing::_));
  EXPECT_THAT(overviewAttempt->overviewInfillOnly, testing::IsTrue());
  EXPECT_EQ(overviewAttempt->version, releasedVersion);

  ASSERT_THAT(textures.tiles(), testing::Not(testing::IsEmpty()));
  ASSERT_THAT(textures.presentationResources(), testing::NotNull());
  ASSERT_THAT(textures.presentationResources()->overviewCapture(), testing::NotNull());
  EXPECT_EQ(textures.presentationResources()->overviewCapture()->identity().version,
            releasedVersion);
  EXPECT_THAT(coordinator.maybeRequestRender(app, selectTool, viewport, &textures),
              testing::IsFalse());
}

TEST(RenderCoordinatorTest, UnsupportedTextSelectionDoesNotRepeatIdlePrewarm) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="100" height="100" viewBox="0 0 100 100">
      <text id="label" x="10" y="40">SVG</text>
    </svg>
  )svg"));
  const auto text = app.document().document().querySelector("#label");
  ASSERT_TRUE(text.has_value());
  app.setSelection(*text);

  ViewportState viewport;
  viewport.paneSize = Vector2d(200.0, 120.0);
  viewport.documentViewBox = Box2d::FromXYWH(0.0, 0.0, 100.0, 100.0);
  viewport.devicePixelRatio = 1.0;
  viewport.resetTo100Percent();
  SelectTool selectTool;
  GlTextureCache textures;
  RenderCoordinator coordinator;
  if (!coordinator.renderer().requiresTextureSnapshotPresentation()) {
    GTEST_SKIP() << "Geode-only owning-tile presentation regression";
  }

  ASSERT_TRUE(coordinator.maybeRequestRender(app, selectTool, viewport, &textures));
  ASSERT_TRUE(DrainCoordinator(coordinator, app, viewport, textures));
  ASSERT_FALSE(textures.tiles().empty()) << "The selected text must remain visible in owning tiles";
  EXPECT_TRUE(coordinator.compositedPresentation().diagnostics().cachedEntity == entt::null)
      << "Text has no complete independently movable tile";
  for (int idleFrame = 0; idleFrame < 4; ++idleFrame) {
    EXPECT_FALSE(coordinator.maybeRequestRender(app, selectTool, viewport, &textures))
        << "An unsupported selected text tile must not keep the worker busy on idle frame "
        << idleFrame;
    EXPECT_FALSE(coordinator.renderWorker().isBusy());
  }

  ASSERT_TRUE(app.setStylePropertyOnSelection("fill", "#00ff00"));
  ASSERT_TRUE(app.flushFrame());
  coordinator.invalidatePresentationAfterDocumentFlush(app, app.document().lastFlushResult());
  ASSERT_EQ(coordinator.pendingSelectedLayerRasterizationEntityForDiagnostics(), text->entity());
  ASSERT_TRUE(coordinator.maybeRequestRender(app, selectTool, viewport, &textures));
  ASSERT_TRUE(DrainCoordinator(coordinator, app, viewport, textures));
  EXPECT_TRUE(coordinator.pendingSelectedLayerRasterizationEntityForDiagnostics() == entt::null)
      << "A forced owning-tile style refresh must clear the selected rasterization obligation";
  for (int idleFrame = 0; idleFrame < 4; ++idleFrame) {
    EXPECT_FALSE(coordinator.maybeRequestRender(app, selectTool, viewport, &textures))
        << "Text style refresh must not restart the selected prewarm on idle frame " << idleFrame;
    EXPECT_FALSE(coordinator.renderWorker().isBusy());
  }
}

TEST(RenderCoordinatorTest, CoveredBoundedResultPresentsAndZoomOutWaitsForOverview) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <rect id="target" x="20" y="20" width="60" height="60" fill="red"/>
    </svg>
  )svg"));
  auto target = app.document().document().querySelector("#target");
  ASSERT_TRUE(target.has_value());
  app.setSelection(*target);

  ViewportState viewport;
  viewport.paneSize = Vector2d(200.0, 120.0);
  viewport.documentViewBox = Box2d::FromXYWH(0.0, 0.0, 100.0, 100.0);
  viewport.devicePixelRatio = 2.0;
  viewport.resetTo100Percent();
  viewport.zoomAround(32.0, viewport.paneCenter());
  ASSERT_TRUE(viewport.rasterViewport().viewportBounded);

  SelectTool selectTool;
  GlTextureCache textures;
  RenderCoordinator coordinator;
  if (!coordinator.renderer().requiresTextureSnapshotPresentation()) {
    GTEST_SKIP() << "Geode-only presentation regression: TinySkia test path lacks a GL context "
                    "for composited texture upload.";
  }

  const auto waitForCoordinator = [&]() {
    return DrainCoordinator(coordinator, app, viewport, textures);
  };

  coordinator.maybeRequestRender(app, selectTool, viewport);
  ASSERT_THAT(coordinator.renderWorker().isBusy(), testing::IsTrue());
  ASSERT_THAT(waitForCoordinator(), testing::IsTrue());
  ASSERT_THAT(textures.tiles(), testing::Not(testing::IsEmpty()));
  EXPECT_THAT(textures.overviewTiles().empty(), testing::IsTrue());
  EXPECT_THAT(coordinator.displayedDocVersion(), testing::Eq(app.document().currentFrameVersion()));

  const Box2d pane(viewport.paneOrigin, viewport.paneOrigin + viewport.paneSize);
  const auto coverage = textures.coverageDiagnostics();
  ASSERT_THAT(coverage.activeTilesViewportBounded, testing::IsTrue());
  ASSERT_THAT(FramePresentation::ActiveRasterCoversPane(coverage, viewport, pane),
              testing::IsTrue());
  const auto shown = coordinator.buildFramePresentation(app, selectTool, viewport, pane,
                                                        SelectionChromeDetail::Full);
  ASSERT_THAT(shown, testing::NotNull());
  EXPECT_THAT(shown->usesOverviewRaster(), testing::IsFalse());

  // Complete active coverage can present now; a later camera expansion still needs repair.
  viewport.zoomAround(1.0 / 32.0, viewport.paneCenter());
  ASSERT_THAT(viewport.rasterViewport().viewportBounded, testing::IsFalse());
  ASSERT_THAT(FramePresentation::ActiveRasterCoversPane(coverage, viewport, pane),
              testing::IsFalse());
  EXPECT_THAT(shown->viewport().zoom, testing::Not(testing::DoubleEq(viewport.zoom)));
  const auto held = coordinator.buildFramePresentation(app, selectTool, viewport, pane,
                                                       SelectionChromeDetail::Full);
  EXPECT_THAT(held, testing::Eq(shown));
  EXPECT_THAT(coordinator.frameRepairPending(), testing::IsTrue());
  EXPECT_THAT(textures.overviewTiles().empty(), testing::IsTrue());
  EXPECT_THAT(shown->usesOverviewRaster(), testing::IsFalse());

  ASSERT_THAT(coordinator.maybeRequestRender(app, selectTool, viewport, &textures),
              testing::IsTrue());
  ASSERT_THAT(waitForCoordinator(), testing::IsTrue());
  EXPECT_THAT(textures.overviewTiles().empty(), testing::IsFalse());
  const auto recovered = coordinator.buildFramePresentation(app, selectTool, viewport, pane,
                                                            SelectionChromeDetail::Full);
  ASSERT_THAT(recovered, testing::NotNull());
  EXPECT_THAT(recovered, testing::Ne(shown));
  EXPECT_THAT(recovered->viewport().zoom, testing::DoubleEq(viewport.zoom));
  EXPECT_THAT(coordinator.frameRepairPending(), testing::IsFalse());
}

TEST(RenderCoordinatorTest, DisplayNoneSelectionSuppressesPreReparseCachedLayer) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 64 64">
      <rect id="target" x="8" y="8" width="16" height="16" fill="red"/>
    </svg>
  )svg"));

  auto target = app.document().document().querySelector("#target");
  ASSERT_TRUE(target.has_value());
  const Entity oldTargetEntity = target->entity();
  app.setSelection(*target);

  RenderCoordinator coordinator;
  coordinator.compositedPresentation().noteCachedTextures(oldTargetEntity, /*version=*/1,
                                                          Vector2i(64, 64));

  app.applyMutation(EditorCommand::ReplaceDocumentCommand(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 64 64">
      <rect id="before" x="0" y="0" width="1" height="1" fill="blue"/>
      <rect id="target" x="8" y="8" width="16" height="16" fill="red"
            style="display:none"/>
    </svg>
  )svg"));
  ASSERT_TRUE(app.flushFrame());

  ASSERT_TRUE(app.selectedElement().has_value());
  const Entity newTargetEntity = app.selectedElement()->entity();
  ASSERT_NE(oldTargetEntity, newTargetEntity)
      << "This regression covers source-reparse selection remap, where the stale texture still "
         "belongs to the pre-reparse entity.";

  EXPECT_EQ(coordinator.suppressedCompositedLayerEntity(app), oldTargetEntity)
      << "A display:none source edit after full reparse must suppress the cached pre-reparse "
         "layer, "
         "not just the remapped hidden selection entity.";
}

TEST(RenderCoordinatorTest, DeletedSelectionSuppressesStaleCachedLayer) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 64 64">
      <g id="Background">
        <rect id="target" x="0" y="0" width="64" height="64" fill="red"/>
      </g>
    </svg>
  )svg"));

  auto target = app.document().document().querySelector("#target");
  ASSERT_TRUE(target.has_value());
  const Entity targetEntity = target->entity();
  app.setSelection(*target);

  RenderCoordinator coordinator;
  coordinator.compositedPresentation().noteCachedTextures(targetEntity, /*version=*/1,
                                                          Vector2i(64, 64));

  ASSERT_TRUE(app.deleteSelectionWithUndo());
  ASSERT_TRUE(app.flushFrame());
  EXPECT_FALSE(app.document().document().querySelector("#target").has_value());
  EXPECT_FALSE(app.selectedElement().has_value());

  EXPECT_EQ(coordinator.suppressedCompositedLayerEntity(app), targetEntity)
      << "Deleting a selected promoted layer must suppress the old cached texture immediately; "
         "otherwise the stale layer keeps drawing until a later full render replaces it.";
  ASSERT_TRUE(coordinator.compositedPresentation().discardCachedTexturesForEntity(targetEntity));
  EXPECT_EQ(coordinator.suppressedCompositedLayerEntity(app), targetEntity)
      << "The presenter still needs the suppression entity after render scheduling discards the "
         "cached texture metadata.";
}

TEST(RenderCoordinatorTest, StyleMutationOnSelectedElementRetainsPresentationUntilFreshRaster) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 64 64">
      <path id="target" d="M 8 8 L 56 8 L 8 56 Z" fill="none" stroke="black"/>
    </svg>
  )svg"));

  auto target = app.document().document().querySelector("#target");
  ASSERT_TRUE(target.has_value());
  const Entity targetEntity = target->entity();
  app.setSelection(*target);

  RenderCoordinator coordinator;
  coordinator.compositedPresentation().noteCachedTextures(
      targetEntity, app.document().currentFrameVersion(), Vector2i(64, 64));
  ASSERT_TRUE(coordinator.compositedPresentation().hasCachedTextures());

  ASSERT_TRUE(app.setStylePropertyOnSelection("fill", "#00ff00"));
  ASSERT_TRUE(app.flushFrame());
  EXPECT_THAT(app.document().lastFlushResult().cacheInvalidatedElements, Contains(targetEntity));

  coordinator.invalidatePresentationAfterDocumentFlush(app, app.document().lastFlushResult());
  EXPECT_TRUE(coordinator.compositedPresentation().hasCachedTextures())
      << "Keep the presented transform until the replacement pixels land";
  EXPECT_EQ(coordinator.pendingSelectedLayerRasterizationEntityForDiagnostics(), targetEntity);
}

TEST(RenderCoordinatorTest, DeletedBackgroundKeepsPresentationUntilReplacementRender) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 64 64">
      <g id="Background">
        <rect id="target" x="0" y="0" width="64" height="64" fill="white"/>
      </g>
      <circle id="foreground" cx="32" cy="32" r="8" fill="blue"/>
    </svg>
  )svg"));

  auto target = app.document().document().querySelector("#target");
  ASSERT_TRUE(target.has_value());
  app.setSelection(*target);

  ViewportState viewport;
  viewport.paneSize = Vector2d(128.0, 128.0);
  viewport.documentViewBox = Box2d::FromXYWH(0.0, 0.0, 64.0, 64.0);
  viewport.devicePixelRatio = 1.0;
  viewport.resetTo100Percent();

  SelectTool selectTool;
  GlTextureCache textures;
  RenderCoordinator coordinator;
  if (!coordinator.renderer().requiresTextureSnapshotPresentation()) {
    GTEST_SKIP() << "Geode-only presentation regression: TinySkia test path lacks a GL context "
                    "for composited texture upload.";
  }
  const std::uint64_t cachedVersion = app.document().currentFrameVersion();
  coordinator.compositedPresentation().noteCachedTextures(entt::null, cachedVersion,
                                                          Vector2i(64, 64));
  ASSERT_TRUE(coordinator.compositedPresentation().hasCachedTextures());

  ASSERT_TRUE(app.deleteSelectionWithUndo());
  ASSERT_TRUE(app.flushFrame());
  ASSERT_FALSE(app.document().document().querySelector("#target").has_value());
  const std::uint64_t deletedVersion = app.document().currentFrameVersion();
  ASSERT_NE(deletedVersion, cachedVersion);

  coordinator.invalidatePresentationAfterDocumentFlush(app, app.document().lastFlushResult());
  EXPECT_TRUE(coordinator.compositedPresentation().hasCachedTextures())
      << "A delete must not blank the whole canvas while the replacement render is pending; that "
         "creates a one-frame checkerboard flicker.";
  coordinator.maybeRequestRender(app, selectTool, viewport, &textures);
  EXPECT_TRUE(coordinator.compositedPresentation().hasCachedTextures())
      << "Render scheduling should keep the previous presentation alive until a current-version "
         "render atomically replaces it.";
  ASSERT_TRUE(coordinator.renderWorker().isBusy());

  EXPECT_TRUE(DrainCoordinator(coordinator, app, viewport, textures));
  EXPECT_EQ(coordinator.displayedDocVersion(), deletedVersion);
  const CompositedPresentation::DiagnosticsSnapshot diagnostics =
      coordinator.compositedPresentation().diagnostics();
  EXPECT_TRUE(diagnostics.hasCachedTextures);
  EXPECT_EQ(diagnostics.cachedVersion, deletedVersion)
      << "The stale presentation should be replaced, not cleared, once the delete render lands.";
}

TEST(RenderCoordinatorTest, DisplayNoneSelectionKeepsPreReparseSuppressionAfterCacheDiscard) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 64 64">
      <rect id="target" x="8" y="8" width="16" height="16" fill="red"/>
    </svg>
  )svg"));

  auto target = app.document().document().querySelector("#target");
  ASSERT_TRUE(target.has_value());
  const Entity oldTargetEntity = target->entity();
  app.setSelection(*target);

  RenderCoordinator coordinator;
  coordinator.compositedPresentation().noteCachedTextures(oldTargetEntity, /*version=*/1,
                                                          Vector2i(64, 64));

  app.applyMutation(EditorCommand::ReplaceDocumentCommand(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 64 64">
      <rect id="before" x="0" y="0" width="1" height="1" fill="blue"/>
      <rect id="target" x="8" y="8" width="16" height="16" fill="red"
            style="display:none"/>
    </svg>
  )svg"));
  ASSERT_TRUE(app.flushFrame());

  ASSERT_EQ(coordinator.suppressedCompositedLayerEntity(app), oldTargetEntity);
  ASSERT_TRUE(coordinator.compositedPresentation().discardCachedTexturesForEntity(oldTargetEntity));

  EXPECT_EQ(coordinator.suppressedCompositedLayerEntity(app), oldTargetEntity)
      << "The presenter asks for suppression after maybeRequestRender has already discarded the "
         "cached presentation state, so the coordinator must remember the pre-reparse layer entity "
         "until the stale texture is replaced.";
}

TEST(RenderCoordinatorTest, DisplayNoneSuppressionSurvivesSelectingDifferentVisibleElement) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 64 64">
      <rect id="hidden-soon" x="8" y="8" width="16" height="16" fill="red"/>
      <rect id="next" x="32" y="8" width="16" height="16" fill="blue"/>
    </svg>
  )svg"));

  auto hiddenSoon = app.document().document().querySelector("#hidden-soon");
  auto next = app.document().document().querySelector("#next");
  ASSERT_TRUE(hiddenSoon.has_value());
  ASSERT_TRUE(next.has_value());
  const Entity hiddenSoonEntity = hiddenSoon->entity();
  app.setSelection(*hiddenSoon);

  RenderCoordinator coordinator;
  coordinator.compositedPresentation().noteCachedTextures(hiddenSoonEntity, /*version=*/1,
                                                          Vector2i(64, 64));

  hiddenSoon->setStyle("display:none");
  ASSERT_EQ(coordinator.suppressedCompositedLayerEntity(app), hiddenSoonEntity);
  ASSERT_TRUE(
      coordinator.compositedPresentation().discardCachedTexturesForEntity(hiddenSoonEntity));

  app.setSelection(*next);

  EXPECT_EQ(coordinator.suppressedCompositedLayerEntity(app), hiddenSoonEntity)
      << "Changing selection before the replacement render lands must not let the stale "
         "display:none elevated layer bleed back into the presenter.";
}

TEST(RenderCoordinatorTest, DisplayNoneSuppressionClearsWhenSameElementBecomesVisible) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 64 64">
      <rect id="target" x="8" y="8" width="16" height="16" fill="red"/>
    </svg>
  )svg"));

  auto target = app.document().document().querySelector("#target");
  ASSERT_TRUE(target.has_value());
  const Entity targetEntity = target->entity();
  app.setSelection(*target);

  RenderCoordinator coordinator;
  coordinator.compositedPresentation().noteCachedTextures(targetEntity, /*version=*/1,
                                                          Vector2i(64, 64));

  target->setStyle("display:none");
  ASSERT_EQ(coordinator.suppressedCompositedLayerEntity(app), targetEntity);

  target->setStyle("");

  EXPECT_TRUE(coordinator.suppressedCompositedLayerEntity(app) == entt::null)
      << "Removing display:none from the same selected element should immediately allow its "
         "cached layer to render again.";
}

TEST_P(RenderWorkerModeTest, MutationAfterTraversalCannotRelabelCapturedPixelsOrChrome) {
  auto document = svg::instantiateSubtree(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
      <rect id="target" x="10" y="10" width="20" height="20" fill="red"/>
    </svg>)svg");
  document.setCanvasSize(100, 100);
  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());
  svg::Renderer renderer;
  RenderWorker renderWorker(workerOptions());
  RenderRequest request(renderer, document);
  request.version = 7;
  request.documentGeneration = 1;
  request.selectedElements = {*target};
  request.captureCpuSnapshot = true;
  std::uint64_t revisionAfterMutation = 0;
  request.afterDocumentCaptureForTesting = [&] {
    target->setAttribute("x", "60");
    revisionAfterMutation = document.handle()->revision();
  };
  renderWorker.requestRender(request);
  const auto result = WaitForRenderResult(renderWorker);
  ASSERT_TRUE(result.has_value());
  ASSERT_NE(result->capturedPresentation, nullptr);
  const auto captured = result->capturedPresentation;
  EXPECT_LT(captured->identity().documentRevision, revisionAfterMutation);
  EXPECT_EQ(captured->identity().version, 7u);
  ASSERT_EQ(captured->objects().size(), 1u);
  ASSERT_EQ(captured->objects().front().chrome.paths.size(), 1u);
  EXPECT_EQ(captured->objects().front().chrome.paths.front().pathDoc.bounds(),
            Box2d::FromXYWH(10.0, 10.0, 20.0, 20.0));
  auto referenceDocument = svg::instantiateSubtree(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
      <rect x="10" y="10" width="20" height="20" fill="red"/>
    </svg>)svg");
  referenceDocument.setCanvasSize(100, 100);
  svg::Renderer reference;
  reference.draw(referenceDocument);
  tests::CompareBitmapToBitmap(FullCanvasPixels(*result), reference.takeSnapshot(),
                               "capture_before_post_traversal_mutation");
}

TEST(RenderCoordinatorTest, OverlayGesturePreviewUsesRepresentedDragTransformForChip) {
  const Entity targetEntity = static_cast<Entity>(42);
  SelectTool::ActiveGesturePreview liveGesturePreview{
      .kind = SelectTool::ActiveGestureKind::Move,
      .corner = SelectionTransformCorner::TopLeft,
      .startBoundsDoc = Box2d::FromXYWH(10.0, 20.0, 30.0, 40.0),
      .documentFromStartDocument = Transform2d::Translate(Vector2d(6.0, -2.0)),
      .currentDocumentDelta = Vector2d(6.0, -2.0),
      .hasMoved = true,
  };
  const SelectTool::ActiveDragPreview liveDragPreview{
      .entity = targetEntity,
      .translation = Vector2d(6.0, -2.0),
      .documentFromCachedDocument = Transform2d::Translate(Vector2d(6.0, -2.0)),
      .dragGeneration = 7,
  };
  const SelectTool::ActiveDragPreview representedDragPreview{
      .entity = targetEntity,
      .translation = Vector2d::Zero(),
      .documentFromCachedDocument = Transform2d(),
      .dragGeneration = 7,
  };

  const std::optional<SelectTool::ActiveGesturePreview> representedGesturePreview =
      OverlayGesturePreviewForPresentation(liveGesturePreview, liveDragPreview,
                                           representedDragPreview);

  ASSERT_TRUE(representedGesturePreview.has_value());
  EXPECT_EQ(representedGesturePreview->currentDocumentDelta, Vector2d::Zero());
  EXPECT_THAT(TransformTranslation(representedGesturePreview->documentFromStartDocument),
              Vector2dNear(Vector2d::Zero(), 1e-9));
}

TEST(RenderCoordinatorTest, OverlayRepresentedTransformMapsLiveAffinePointsToRepresented) {
  const Entity targetEntity = static_cast<Entity>(42);
  const Transform2d liveDocumentFromStartDocument = Transform2d::Translate(Vector2d(18.0, -3.0)) *
                                                    Transform2d::Scale(Vector2d(2.2, 1.1)) *
                                                    Transform2d::Rotate(0.6);
  const Transform2d representedDocumentFromStartDocument =
      Transform2d::Translate(Vector2d(10.0, 5.0)) * Transform2d::Scale(Vector2d(1.5, 0.8)) *
      Transform2d::Rotate(0.25);
  const SelectTool::ActiveDragPreview liveDragPreview{
      .entity = targetEntity,
      .documentFromCachedDocument = liveDocumentFromStartDocument,
      .dragGeneration = 7,
  };
  const SelectTool::ActiveDragPreview representedDragPreview{
      .entity = targetEntity,
      .documentFromCachedDocument = representedDocumentFromStartDocument,
      .dragGeneration = 7,
  };

  const Transform2d representedDocumentFromLiveDocument =
      OverlayDocumentFromSourceDragPreview(liveDragPreview, representedDragPreview);
  for (const Vector2d point : {Vector2d(0.0, 0.0), Vector2d(10.0, 4.0), Vector2d(6.0, 12.0)}) {
    const Vector2d representedFromLive = representedDocumentFromLiveDocument.transformPosition(
        liveDocumentFromStartDocument.transformPosition(point));
    const Vector2d represented = representedDocumentFromStartDocument.transformPosition(point);
    EXPECT_NEAR(representedFromLive.x, represented.x, 1e-9) << "x mismatch at " << point;
    EXPECT_NEAR(representedFromLive.y, represented.y, 1e-9) << "y mismatch at " << point;
  }
}

TEST(RenderCoordinatorTest, SplitPreviewFromStaleCanvasEpochIsRejected) {
  RenderResult::CompositedPreview preview;
  preview.entity = Entity(7);
  RenderResult::CompositedTile segment;
  segment.id = "segment-0";
  segment.rasterCanvasSize = Vector2i(3203, 1838);
  preview.tiles.push_back(segment);

  EXPECT_FALSE(ShouldPresentCompositedPreviewForViewport(preview, Vector2i(1896, 1088)));
}

TEST(RenderCoordinatorTest, SplitPreviewFromCurrentCanvasEpochIsAccepted) {
  RenderResult::CompositedPreview preview;
  preview.entity = Entity(7);
  RenderResult::CompositedTile segment;
  segment.id = "segment-0";
  segment.rasterCanvasSize = Vector2i(1896, 1088);
  preview.tiles.push_back(segment);
  RenderResult::CompositedTile layer;
  layer.kind = RenderResult::CompositedTile::Kind::Layer;
  layer.id = "layer-7";
  layer.rasterCanvasSize = Vector2i(1897, 1087);
  preview.tiles.push_back(layer);

  EXPECT_TRUE(ShouldPresentCompositedPreviewForViewport(preview, Vector2i(1896, 1088)));
}

TEST(RenderCoordinatorTest, FullCanvasPreviewCanStretchAcrossCanvasEpochs) {
  RenderResult::CompositedPreview preview;
  preview.entity = Entity(7);
  RenderResult::CompositedTile fullCanvas;
  fullCanvas.id = "full-canvas";
  fullCanvas.rasterCanvasSize = Vector2i(3203, 1838);
  preview.tiles.push_back(fullCanvas);

  EXPECT_TRUE(ShouldPresentCompositedPreviewForViewport(preview, Vector2i(1896, 1088)));
}

TEST(RenderWorkerTest, FullCanvasTextureAllocationFailureNeverReadsBack) {
  ::testing::NiceMock<svg::tests::MockRendererInterface> renderer;
  EXPECT_CALL(renderer, takeTextureSnapshot())
      .WillOnce(::testing::Return(std::shared_ptr<const svg::RendererTextureSnapshot>{}));
  EXPECT_CALL(renderer, takeSnapshot()).Times(0);
  std::shared_ptr<const svg::RendererTextureSnapshot> texture;
  EXPECT_TRUE(CaptureFullCanvasTextureSnapshot(renderer, texture));
  EXPECT_THAT(texture, ::testing::IsNull());
}

// A successful texture capture reports no fallback and touches no CPU snapshot.
TEST(RenderWorkerTest, FullCanvasTextureCaptureSuccessReportsNoFallback) {
  ::testing::NiceMock<svg::tests::MockRendererInterface> renderer;
  class FakeTexture final : public svg::RendererTextureSnapshot {
  public:
    [[nodiscard]] Vector2i dimensions() const override { return Vector2i(4, 4); }
    [[nodiscard]] svg::AlphaType alphaType() const override {
      return svg::AlphaType::Premultiplied;
    }
  };
  ON_CALL(renderer, takeTextureSnapshot())
      .WillByDefault(::testing::Return(std::make_shared<FakeTexture>()));
  EXPECT_CALL(renderer, takeSnapshot()).Times(0);

  std::shared_ptr<const svg::RendererTextureSnapshot> texture;
  const bool fellBack = CaptureFullCanvasTextureSnapshot(renderer, texture);

  EXPECT_THAT(fellBack, ::testing::IsFalse());
  EXPECT_THAT(texture, ::testing::NotNull());
}

TEST_P(RenderWorkerModeTest, PersistentSelectionCaptureCertifiesTheActualPromotedLayer) {
  auto document = svg::instantiateSubtree(
      R"(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100"><rect id="r" x="10" y="10" width="20" height="20" fill="red"/></svg>)");
  document.setCanvasSize(100, 100);
  const auto selected = document.querySelector("#r");
  ASSERT_THAT(selected, testing::Ne(std::nullopt));
  const Entity entity = selected->entity();
  svg::Renderer renderer;
  RenderWorker worker(workerOptions());
  RenderRequest request(renderer, document);
  request.version = 1;
  request.documentGeneration = 1;
  request.selectedEntity = entity;
  request.selectedElements = {*selected};
  worker.requestRender(request);
  const auto result = WaitForRenderResult(worker);
  ASSERT_THAT(result, testing::Ne(std::nullopt));
  ASSERT_THAT(result->capturedPresentation, testing::Ne(nullptr));
  ASSERT_THAT(result->compositedPreview, testing::Ne(std::nullopt));
  ASSERT_THAT(
      result->compositedPreview->tiles,
      testing::Contains(testing::Field(&RenderResult::CompositedTile::layerEntity, entity)));
  EXPECT_TRUE(result->capturedPresentation->canProject(entity))
      << "certification follows rendered layer ownership, not the presence of a drag request";
}

TEST_P(RenderWorkerModeTest, OverviewCapturePreservesPromotedSelectionTopology) {
  auto document = svg::instantiateSubtree(
      R"(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100"><rect id="r" x="10" y="10" width="20" height="20" fill="red"/></svg>)");
  document.setCanvasSize(100, 100);
  const auto selected = document.querySelector("#r");
  ASSERT_THAT(selected, testing::Ne(std::nullopt));
  const Entity entity = selected->entity();
  svg::Renderer renderer;
  RenderWorker worker(workerOptions());
  RenderRequest request(renderer, document);
  request.version = 1;
  request.documentGeneration = 1;
  request.selectedEntity = entity;
  request.selectedElements = {*selected};
  request.overviewInfillOnly = true;
  worker.requestRender(request);
  const auto result = WaitForRenderResult(worker);
  ASSERT_THAT(result, testing::Ne(std::nullopt));
  ASSERT_THAT(result->compositedPreview, testing::Ne(std::nullopt));
  EXPECT_THAT(result->compositedPreview->tiles,
              testing::Contains(testing::AllOf(
                  testing::Field(&RenderResult::CompositedTile::kind,
                                 RenderResult::CompositedTile::Kind::Layer),
                  testing::Field(&RenderResult::CompositedTile::layerEntity, entity))));
  ASSERT_THAT(result->capturedPresentation, testing::Ne(nullptr));
  EXPECT_TRUE(result->capturedPresentation->canProject(entity));
}

#if DONNER_THREADING_ENABLED
INSTANTIATE_TEST_SUITE_P(Modes, RenderWorkerModeTest,
                         ::testing::Values(RenderThreadMode::Dedicated, RenderThreadMode::Inline),
                         RenderThreadModeName);
#else
INSTANTIATE_TEST_SUITE_P(Modes, RenderWorkerModeTest, ::testing::Values(RenderThreadMode::Inline),
                         RenderThreadModeName);
#endif

#if DONNER_THREADING_ENABLED
TEST(RenderWorkerSchedulerTest, DedicatedModeRendersWithActiveTaskSchedulerWorkers) {
  std::string wideScene =
      "<svg xmlns='http://www.w3.org/2000/svg' width='64' height='36' viewBox='0 0 64 36'>"
      "<style>.a{fill:#c03}.b{fill:#3c0;stroke:#222}rect.c{fill:#03c}</style>";
  static constexpr const char* kClasses[] = {"a", "b", "c"};
  for (int i = 0; i < 1088; ++i) {
    wideScene += "<rect class='" + std::string(kClasses[i % 3]) + "' x='" + std::to_string(i % 64) +
                 "' y='" + std::to_string(i / 64 * 2) + "' width='1' height='2'/>";
  }
  wideScene += "<rect id='target' class='a' x='8' y='4' width='16' height='12'/></svg>";

  tasks::TaskScheduler scheduler({.workerCount = 2});

  struct RunOutcome {
    svg::RendererBitmap bitmap;
    std::uint64_t scheduledPasses = 0;
  };

  auto renderScene = [&](RenderThreadMode mode, tasks::TaskScheduler* activeScheduler,
                         RunOutcome& outcome) {
    svg::SVGDocument document = svg::instantiateSubtree(wideScene);
    auto target = document.querySelector("#target");
    ASSERT_THAT(target, ::testing::Optional(::testing::_));
    const Entity targetEntity = target->entity();

    svg::RendererOptions rendererOptions;
    if (activeScheduler != nullptr) {
      rendererOptions.scheduler = activeScheduler;
    } else {
      rendererOptions.threading = svg::RendererThreading::Serial;
    }
    svg::Renderer renderer(rendererOptions);
    RenderWorker worker({.mode = mode, .scheduler = activeScheduler});

    RenderRequest firstRequest(renderer, document);
    firstRequest.version = 1;
    firstRequest.documentGeneration = 1;
    firstRequest.selectedEntity = targetEntity;
    firstRequest.captureCpuSnapshot = true;
    worker.requestRender(firstRequest);
    const std::optional<RenderResult> firstResult = WaitForRenderResult(worker);
    ASSERT_THAT(firstResult, ::testing::Optional(::testing::_));

    target->setAttribute("x", "24");
    target->setStyle("fill: #70c1b3");

    RenderRequest secondRequest(renderer, document);
    secondRequest.version = 2;
    secondRequest.documentGeneration = 1;
    secondRequest.selectedEntity = targetEntity;
    secondRequest.captureCpuSnapshot = true;
    worker.requestRender(secondRequest);
    const std::optional<RenderResult> secondResult = WaitForRenderResult(worker);
    ASSERT_THAT(secondResult, ::testing::Optional(::testing::_));

    worker.shutdown();
    outcome.bitmap = FullCanvasPixels(*secondResult);
    outcome.scheduledPasses = svg::internal::CaptureRenderingFrameWork(document).scheduledPasses;
  };

  RunOutcome dedicated;
  ASSERT_NO_FATAL_FAILURE(renderScene(RenderThreadMode::Dedicated, &scheduler, dedicated));
  RunOutcome inlineOutcome;
  ASSERT_NO_FATAL_FAILURE(renderScene(RenderThreadMode::Inline, nullptr, inlineOutcome));

  EXPECT_THAT(dedicated.scheduledPasses, ::testing::Gt(0u))
      << "Dedicated render with an active TaskScheduler must execute a scheduled style pass";
  EXPECT_THAT(inlineOutcome.scheduledPasses, ::testing::Eq(0u))
      << "Serial inline reference render must not schedule tasks";
  ASSERT_THAT(dedicated.bitmap.empty(), ::testing::IsFalse());
  tests::CompareBitmapToBitmap(dedicated.bitmap, inlineOutcome.bitmap,
                               "dedicated_with_scheduler_matches_inline",
                               tests::PixelmatchIdentityParams());
}
#endif  // DONNER_THREADING_ENABLED

}  // namespace

#if DONNER_THREADING_ENABLED
// ---------------------------------------------------------------------------
// Wall-clock budgets for work the correctness suites check only by ordering. The
// render coordinator and sample thumbnail suites assert that these paths do not wait
// for a document writer, a slow readback or dispensable thumbnail work; these cases
// keep the latency budgets they used to assert, in the manual perf target.
// ---------------------------------------------------------------------------
namespace {

constexpr auto kWriterSnapshotBudget = std::chrono::milliseconds(100);
constexpr auto kThumbnailPreemptionBudget = std::chrono::milliseconds(700);
constexpr auto kThumbnailShutdownBudget = std::chrono::milliseconds(250);

constexpr std::string_view kWallclockHiddenRectSvg =
    R"(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
         <rect id="visible" x="10" y="10" width="20" height="20" fill="red"/>
         <rect id="hidden" x="50" y="50" width="20" height="20" fill="blue" display="none"/>
       </svg>)";

constexpr std::string_view kWallclockTwoRectSvg =
    R"(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
         <rect id="r1" x="10" y="10" width="20" height="20" fill="red"/>
         <rect id="r2" x="50" y="50" width="20" height="20" fill="blue"/>
       </svg>)";

/// Times `snapshot` on another thread while a writer holds the document's write lock, released
/// only once the snapshot returns. @return The snapshot's duration, or nothing if it was still
/// blocked when the stall guard expired.
template <typename SnapshotFn>
std::optional<std::chrono::steady_clock::duration> TimeWhileDocumentWriterHolds(
    EditorApp& app, SnapshotFn&& snapshot) {
  std::promise<void> writerReady;
  std::promise<void> releaseWriter;
  auto release = releaseWriter.get_future();
  auto writer = std::async(std::launch::async, [&] {
    auto access = app.document().document().writeAccess();
    writerReady.set_value();
    release.wait();
  });
  writerReady.get_future().wait();
  const auto start = std::chrono::steady_clock::now();
  auto result = std::async(std::launch::async, std::forward<SnapshotFn>(snapshot));
  const bool returned =
      result.wait_until(tests::HangGuard().deadline()) == std::future_status::ready;
  const auto elapsed = std::chrono::steady_clock::now() - start;
  releaseWriter.set_value();
  writer.get();
  (void)result.get();
  if (!returned) {
    return std::nullopt;
  }
  return elapsed;
}

ViewportState WallclockViewport() {
  ViewportState viewport;
  viewport.documentViewBox = Box2d::FromXYWH(0.0, 0.0, 100.0, 100.0);
  viewport.devicePixelRatio = 1.0;
  viewport.paneOrigin = Vector2d::Zero();
  viewport.paneSize = Vector2d(100.0, 100.0);
  viewport.resetTo100Percent();
  return viewport;
}

/// Installs a captured scene of the current selection as the coordinator's accepted presentation,
/// as a finished worker render would, without a GPU context.
void AcceptWallclockCapturedScene(RenderCoordinator& coordinator, EditorApp& app) {
  std::vector<Entity> independent;
  for (const auto& element : app.selectedElements()) {
    independent.push_back(element.entity());
  }
  const auto capture = CapturedPresentation::Capture(
      app.document().document(),
      PresentationIdentity{.captureId = 1,
                           .documentGeneration = app.document().documentGeneration(),
                           .version = app.document().currentFrameVersion(),
                           .geometryRevision = app.document().nonTransformRevision(),
                           .fontResourceRevision = app.document().fontResourceRevision()},
      app.selectedElements(), {}, independent, {}, std::nullopt);
  ASSERT_NE(capture, nullptr);
  std::vector<GlTextureCache::TileView> tiles;
  for (const auto& object : capture->objects()) {
    GlTextureCache::TileView tile;
    tile.texture = 1;
    tile.kind = RenderResult::CompositedTile::Kind::Layer;
    tile.layerEntity = object.entity;
    tile.canvasOffsetDoc = -capture->documentOrigin();
    tile.bitmapDimsDoc = Vector2d(2048.0, 2048.0);
    tile.bitmapDimsPx = Vector2i(2048, 2048);
    tiles.push_back(tile);
  }
  coordinator.compositedPresentation().notePreparedResources(
      FramePresentationTestAccess::resources(capture, std::move(tiles)),
      independent.empty() ? Entity(entt::null) : independent.front(), std::nullopt);
}

/// A thumbnail renderer whose readback takes 1.5 s unless the worker cancels it.
class SlowReadbackRenderer : public svg::tests::MockRendererInterface {
public:
  explicit SlowReadbackRenderer(std::shared_ptr<std::atomic<bool>> entered)
      : entered_(std::move(entered)) {}

  svg::RendererBitmap takeSnapshotInterruptibly(
      const std::function<bool()>& shouldCancel) const override {
    entered_->store(true, std::memory_order_release);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(1500);
    while (std::chrono::steady_clock::now() < deadline) {
      if (shouldCancel && shouldCancel()) {
        return {};
      }
      std::this_thread::sleep_for(tests::kPollInterval);
    }
    return makeDummyBitmap();
  }

private:
  std::shared_ptr<std::atomic<bool>> entered_;
};

SampleThumbnailRenderRequest WallclockThumbnailRequest(std::uint64_t key,
                                                       svg::RendererInterface& nativeRenderer) {
  return SampleThumbnailRenderRequest{
      .key = key,
      .source =
          R"(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 32 24"><rect width="32" height="24" fill="#e02020"/></svg>)",
      .dimensions = Vector2i(48, 36),
      .nativeRenderer = &nativeRenderer,
  };
}

TEST(RenderCoordinatorWallclockTest, WriterSnapshotsMeetLatencyBudget) {
  if (!kRenderWorkerWallclockTestsEnabled) {
    GTEST_SKIP() << "Runner-speed-sensitive wall-clock budget test runs in the manual perf "
                    "target //donner/editor/tests:render_worker_wallclock_tests.";
  }
  {
    EditorApp app;
    ASSERT_TRUE(app.loadFromString(kWallclockHiddenRectSvg));
    app.document().document().setThreadingMode(svg::ThreadingMode::ConcurrentDom);
    RenderCoordinator coordinator;
    const auto hidden = app.document().document().querySelector("#hidden");
    ASSERT_TRUE(hidden.has_value());
    app.setSelection(*hidden);
    ASSERT_NE(coordinator.suppressedCompositedLayerEntity(app), Entity(entt::null));
    const auto suppression = TimeWhileDocumentWriterHolds(
        app, [&] { return coordinator.suppressedCompositedLayerEntity(app); });
    ASSERT_TRUE(suppression.has_value()) << "the suppression snapshot waited for the writer";
    EXPECT_LT(*suppression, kWriterSnapshotBudget);
    const auto visibility = TimeWhileDocumentWriterHolds(
        app, [&] { return coordinator.selectedElementIsDisplayNone(app); });
    ASSERT_TRUE(visibility.has_value()) << "the visibility snapshot waited for the writer";
    EXPECT_LT(*visibility, kWriterSnapshotBudget);
  }
  {
    EditorApp app;
    ASSERT_TRUE(app.loadFromString(kWallclockTwoRectSvg));
    RenderCoordinator coordinator;
    SelectTool tool;
    GlTextureCache textures;
    const ViewportState viewport = WallclockViewport();
    const Box2d pane(viewport.paneOrigin, viewport.paneOrigin + viewport.paneSize);
    tool.onMouseDown(app, Vector2d(15.0, 15.0), MouseModifiers{});
    ASSERT_NO_FATAL_FAILURE(AcceptWallclockCapturedScene(coordinator, app));
    ASSERT_NE(
        coordinator.buildFramePresentation(app, tool, viewport, pane, SelectionChromeDetail::Full),
        nullptr);
    tool.onMouseMove(app, Vector2d(25.0, 15.0), true);
    app.document().document().setThreadingMode(svg::ThreadingMode::ConcurrentDom);
    const auto frame = TimeWhileDocumentWriterHolds(app, [&] {
      return coordinator.buildFramePresentation(app, tool, viewport, pane,
                                                SelectionChromeDetail::Full);
    });
    ASSERT_TRUE(frame.has_value()) << "the busy drag frame waited for the writer";
    EXPECT_LT(*frame, kWriterSnapshotBudget);
  }
}

TEST(SampleThumbnailWallclockTest, MainDocumentPreemptsSlowReadbackWithinBudget) {
  if (!kRenderWorkerWallclockTestsEnabled) {
    GTEST_SKIP() << "Runner-speed-sensitive wall-clock budget test runs in the manual perf "
                    "target //donner/editor/tests:render_worker_wallclock_tests.";
  }
  ::testing::NiceMock<svg::tests::MockRendererInterface> thumbnailRoot;
  const auto readbackEntered = std::make_shared<std::atomic<bool>>(false);
  EXPECT_CALL(thumbnailRoot, createOffscreenInstance())
      .WillOnce(::testing::Return(::testing::ByMove(std::unique_ptr<svg::RendererInterface>(
          std::make_unique<::testing::NiceMock<SlowReadbackRenderer>>(readbackEntered)))));
  svg::SVGDocument document =
      svg::instantiateSubtree(R"svg(<rect width="64" height="48" fill="#2050e0"/>)svg");
  document.setCanvasSize(64, 48);
  svg::Renderer documentRenderer;
  RenderWorker renderer;
  ASSERT_TRUE(renderer.requestSampleThumbnail(WallclockThumbnailRequest(51u, thumbnailRoot)));
  ASSERT_TRUE(WaitUntil([&] { return readbackEntered->load(std::memory_order_acquire); }))
      << "the thumbnail never reached its readback";

  RenderRequest mainRequest(documentRenderer, document);
  mainRequest.version = 2u;
  mainRequest.documentGeneration = 2u;
  const auto start = std::chrono::steady_clock::now();
  renderer.requestRender(mainRequest);
  const std::optional<RenderResult> result = WaitForRenderResult(renderer);
  const auto elapsed = std::chrono::steady_clock::now() - start;
  ASSERT_TRUE(result.has_value());
  EXPECT_LT(elapsed, kThumbnailPreemptionBudget)
      << "Main-document work must not wait behind a low-priority readback";
}

TEST(SampleThumbnailWallclockTest, ShutdownCancelsActiveThumbnailWithinBudget) {
  if (!kRenderWorkerWallclockTestsEnabled) {
    GTEST_SKIP() << "Runner-speed-sensitive wall-clock budget test runs in the manual perf "
                    "target //donner/editor/tests:render_worker_wallclock_tests.";
  }
  svg::Renderer thumbnailRoot;
  RenderWorker renderer;
  renderer.setSampleThumbnailRenderDelayForTesting(std::chrono::seconds(5));
  ASSERT_TRUE(renderer.requestSampleThumbnail(WallclockThumbnailRequest(62u, thumbnailRoot)));
  ASSERT_TRUE(WaitUntil([&] { return renderer.sampleThumbnailRenderStats().active; }));

  const auto start = std::chrono::steady_clock::now();
  renderer.shutdown();
  EXPECT_LT(std::chrono::steady_clock::now() - start, kThumbnailShutdownBudget)
      << "Shutdown must not wait for dispensable background thumbnail work";
}

TEST(CapturedPresentationTest, CaptureRejectsForeignSelectionWithoutTouchingForeignRegistry) {
  svg::SVGDocument doc;
  svg::SVGDocument foreignDoc;
  const svg::SVGElement foreignElement = foreignDoc.svgElement();
  foreignDoc.setThreadingMode(svg::ThreadingMode::ConcurrentDom);

  std::atomic<bool> writerReady = false;
  std::atomic<bool> releaseWriter = false;
  std::thread foreignWriter([&]() {
    svg::DocumentWriteAccess access = foreignDoc.writeAccess();
    (void)access;
    writerReady.store(true, std::memory_order_release);
    while (!releaseWriter.load(std::memory_order_acquire)) {
      std::this_thread::yield();
    }
  });
  while (!writerReady.load(std::memory_order_acquire)) {
    std::this_thread::yield();
  }

  const std::array<svg::SVGElement, 1> foreignSelection{foreignElement};
  const auto capture = CapturedPresentation::Capture(
      doc,
      PresentationIdentity{
          .captureId = 1, .documentGeneration = 1, .version = 1, .geometryRevision = 1},
      foreignSelection);
  EXPECT_EQ(capture, nullptr);

  releaseWriter.store(true, std::memory_order_release);
  foreignWriter.join();
}

TEST(RenderWorkerSampleThumbnailTest, CompletedThumbnailPopulatesStageTimings) {
  svg::Renderer thumbnailRoot;
  RenderWorker worker;
  ASSERT_TRUE(worker.requestSampleThumbnail(WallclockThumbnailRequest(101u, thumbnailRoot)));

  std::optional<SampleThumbnailRenderResult> result;
  ASSERT_TRUE(WaitUntil([&] {
    result = worker.pollSampleThumbnailResult();
    return result.has_value();
  }));
  ASSERT_TRUE(result.has_value());
  EXPECT_EQ(result->outcome, SampleThumbnailRenderOutcome::Rendered);
  EXPECT_GE(result->stageTimings.offscreenAcquireMs, 0.0);
  EXPECT_GE(result->stageTimings.parseMs, 0.0);
  EXPECT_GE(result->stageTimings.prepareMs, 0.0);
  EXPECT_GE(result->stageTimings.drawMs, 0.0);
  EXPECT_GE(result->stageTimings.snapshotMs, 0.0);
  EXPECT_DOUBLE_EQ(result->stageTimings.cancelLatencyMs, 0.0);

  const SampleThumbnailRenderStats stats = worker.sampleThumbnailRenderStats();
  EXPECT_EQ(stats.rendered, 1u);
  EXPECT_EQ(stats.cancelled, 0u);
  EXPECT_DOUBLE_EQ(stats.lastStageTimings.offscreenAcquireMs,
                   result->stageTimings.offscreenAcquireMs);
  EXPECT_DOUBLE_EQ(stats.lastStageTimings.cancelLatencyMs, 0.0);
  EXPECT_DOUBLE_EQ(stats.lastStageTimings.parseMs, result->stageTimings.parseMs);
  EXPECT_DOUBLE_EQ(stats.lastStageTimings.prepareMs, result->stageTimings.prepareMs);
  EXPECT_DOUBLE_EQ(stats.lastStageTimings.drawMs, result->stageTimings.drawMs);
  EXPECT_DOUBLE_EQ(stats.lastStageTimings.snapshotMs, result->stageTimings.snapshotMs);
}

TEST(RenderWorkerSampleThumbnailTest, CancelledThumbnailRecordsCancelLatencyAndSkipsDraw) {
  ::testing::NiceMock<svg::tests::MockRendererInterface> thumbnailRoot;
  auto offscreen = std::make_unique<::testing::NiceMock<svg::tests::MockRendererInterface>>();
  EXPECT_CALL(*offscreen, beginFrame(::testing::_)).Times(0);
  EXPECT_CALL(*offscreen, takeSnapshotInterruptibly(::testing::_)).Times(0);
  EXPECT_CALL(thumbnailRoot, createOffscreenInstance())
      .WillOnce(::testing::Return(
          ::testing::ByMove(std::unique_ptr<svg::RendererInterface>(std::move(offscreen)))));

  RenderWorker worker;
  worker.setSampleThumbnailRenderDelayForTesting(std::chrono::milliseconds(500));
  ASSERT_TRUE(worker.requestSampleThumbnail(WallclockThumbnailRequest(102u, thumbnailRoot)));
  ASSERT_TRUE(WaitUntil([&] { return worker.sampleThumbnailRenderStats().active; }));

  worker.cancelSampleThumbnailWork();
  ASSERT_TRUE(WaitUntil([&] {
    const SampleThumbnailRenderStats stats = worker.sampleThumbnailRenderStats();
    return !stats.active && stats.completed == 1u;
  }));

  const SampleThumbnailRenderStats cancelledStats = worker.sampleThumbnailRenderStats();
  EXPECT_EQ(cancelledStats.cancelled, 1u);
  EXPECT_EQ(cancelledStats.rendered, 0u);
  EXPECT_GE(cancelledStats.lastStageTimings.offscreenAcquireMs, 0.0);
  EXPECT_GT(cancelledStats.lastStageTimings.cancelLatencyMs, 0.0);
  EXPECT_DOUBLE_EQ(cancelledStats.lastStageTimings.drawMs, 0.0);
  EXPECT_DOUBLE_EQ(cancelledStats.lastStageTimings.snapshotMs, 0.0);

  // A follow-up uncancelled thumbnail must reset cancel latency back to 0.0.
  svg::Renderer realThumbnailRoot;
  worker.setSampleThumbnailRenderDelayForTesting(std::chrono::milliseconds(0));
  ASSERT_TRUE(worker.requestSampleThumbnail(WallclockThumbnailRequest(103u, realThumbnailRoot)));

  std::optional<SampleThumbnailRenderResult> followUp;
  ASSERT_TRUE(WaitUntil([&] {
    followUp = worker.pollSampleThumbnailResult();
    return followUp.has_value();
  }));
  ASSERT_TRUE(followUp.has_value());
  EXPECT_EQ(followUp->outcome, SampleThumbnailRenderOutcome::Rendered);
  EXPECT_DOUBLE_EQ(followUp->stageTimings.cancelLatencyMs, 0.0);

  const SampleThumbnailRenderStats followUpStats = worker.sampleThumbnailRenderStats();
  EXPECT_EQ(followUpStats.rendered, 1u);
  EXPECT_EQ(followUpStats.cancelled, 1u);
  EXPECT_DOUBLE_EQ(followUpStats.lastStageTimings.cancelLatencyMs, 0.0);
  EXPECT_DOUBLE_EQ(followUpStats.lastStageTimings.offscreenAcquireMs,
                   followUp->stageTimings.offscreenAcquireMs);
}

}  // namespace
#endif  // DONNER_THREADING_ENABLED

}  // namespace donner::editor
