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

TEST(RenderWorkerPresentationPolicyTest, LayerPanelFixtureDownsamplesTheSameHighZoomCrop) {
  for (const Vector2d panDocPoint : {Vector2d(302.0, 390.0), Vector2d(435.0, 350.0)}) {
    SCOPED_TRACE(::testing::PrintToString(panDocPoint));
    const EditorRasterViewport full = SplashDonnerHighZoomRasterViewport(panDocPoint, 2.0);
    const EditorRasterViewport reduced = SplashDonnerHighZoomRasterViewport(panDocPoint);

    EXPECT_THAT(full.viewportBounded, ::testing::IsTrue());
    EXPECT_THAT(reduced.viewportBounded, ::testing::IsTrue());
    EXPECT_THAT(full.semanticCanvasSizePx, ::testing::Eq(Vector2i(ViewportState::kMaxCanvasDim,
                                                                  ViewportState::kMaxCanvasDim)));
    EXPECT_THAT(reduced.semanticCanvasSizePx, ::testing::Eq(Vector2i(1784, 1024)));
    EXPECT_THAT(full.outputSizePx, ::testing::Eq(Vector2i(2296, 1536)));
    EXPECT_THAT(reduced.outputSizePx, ::testing::Eq(Vector2i(287, 192)));
    EXPECT_THAT(full.documentRect, ::testing::Eq(Box2d::FromXYWH(
                                       panDocPoint.x - 71.75, panDocPoint.y - 48.0, 143.5, 96.0)));
    EXPECT_THAT(reduced.documentRect, ::testing::Eq(full.documentRect));
    const Transform2d reducedOutputFromDocument =
        full.outputFromDocument * Transform2d::Scale(0.125);
    EXPECT_THAT(reduced.outputFromDocument.data,
                ::testing::ElementsAreArray(reducedOutputFromDocument.data));
    EXPECT_THAT(reduced.outputFromDocument.transformPosition(panDocPoint),
                ::testing::Eq(Vector2d(143.5, 96.0)));
  }
}

TEST(RenderWorkerPresentationPolicyTest, TexturePresentationSkipsFinalSnapshotWhenTilesExist) {
  const PresentationSnapshotPlan plan = ChoosePresentationSnapshotPlan(
      /*hasCompositedPreview=*/true, /*fullCanvasPresentationAllowed=*/false,
      /*requiresTextureSnapshotPresentation=*/true,
      /*captureCpuSnapshot=*/false);

  EXPECT_FALSE(plan.captureCpuSnapshot);
  EXPECT_FALSE(plan.captureTextureSnapshot);
}

TEST(RenderWorkerPresentationPolicyTest, TexturePresentationCapturesFallbackWhenTilesAreMissing) {
  const PresentationSnapshotPlan plan = ChoosePresentationSnapshotPlan(
      /*hasCompositedPreview=*/false, /*fullCanvasPresentationAllowed=*/true,
      /*requiresTextureSnapshotPresentation=*/true,
      /*captureCpuSnapshot=*/false);

  EXPECT_FALSE(plan.captureCpuSnapshot);
  EXPECT_TRUE(plan.captureTextureSnapshot);
}

namespace {

class TileTransportTexture final : public svg::RendererTextureSnapshot {
public:
  svg::RendererTextureSnapshotBackend backend() const override {
    return svg::RendererTextureSnapshotBackend::Geode;
  }
  Vector2i dimensions() const override { return Vector2i(1, 1); }
  svg::AlphaType alphaType() const override { return svg::AlphaType::Premultiplied; }
  svg::RendererBitmap takeSnapshot() const override {
    ++captures;
    return failCapture ? svg::RendererBitmap{}
                       : svg::tests::MockRendererInterface::makeDummyBitmap();
  }

  mutable int captures = 0;
  bool failCapture = false;
};

}  // namespace

TEST(RenderWorkerTileTransportTest, GpuReceiverKeepsTextureWithoutReadback) {
  auto original = std::make_shared<TileTransportTexture>();
  std::shared_ptr<const svg::RendererTextureSnapshot> texture = original;
  svg::RendererBitmap bitmap;
  EXPECT_TRUE(CanPresentTilePayload(true, bitmap, texture, {}));
  EXPECT_THAT(texture, ::testing::Eq(original));
  EXPECT_THAT(original->captures, ::testing::Eq(0));
  EXPECT_TRUE(bitmap.empty());
}

TEST(RenderWorkerTileTransportTest, CpuReceiverRefusesGpuTextureWithoutReadback) {
  auto original = std::make_shared<TileTransportTexture>();
  std::shared_ptr<const svg::RendererTextureSnapshot> texture = original;
  svg::RendererBitmap bitmap;
  EXPECT_FALSE(CanPresentTilePayload(false, bitmap, texture, {}));
  EXPECT_THAT(texture, ::testing::Eq(original));
  EXPECT_THAT(original->captures, ::testing::Eq(0));
  EXPECT_TRUE(bitmap.empty());
}

TEST(RenderWorkerTileTransportTest, GpuReceiverRefusesCpuFallback) {
  std::shared_ptr<const svg::RendererTextureSnapshot> texture;
  const svg::RendererBitmap bitmap = svg::tests::MockRendererInterface::makeDummyBitmap();
  EXPECT_FALSE(CanPresentTilePayload(true, bitmap, texture, {}));
  EXPECT_TRUE(CanPresentTilePayload(false, bitmap, texture, {}));
}

TEST(RenderWorkerTileTransportTest, GpuReceiverRefusesRedundantCpuPixels) {
  auto original = std::make_shared<TileTransportTexture>();
  const svg::RendererBitmap bitmap = svg::tests::MockRendererInterface::makeDummyBitmap();
  EXPECT_FALSE(CanPresentTilePayload(true, bitmap, original, {}));
  EXPECT_EQ(original->captures, 0);
}

TEST(RenderWorkerTileTransportTest, CancelledCaptureDoesNotReadback) {
  auto original = std::make_shared<TileTransportTexture>();
  std::shared_ptr<const svg::RendererTextureSnapshot> texture = original;
  svg::RendererBitmap bitmap;
  EXPECT_FALSE(CanPresentTilePayload(false, bitmap, texture, []() { return true; }));
  EXPECT_THAT(texture, ::testing::Eq(original));
  EXPECT_THAT(original->captures, ::testing::Eq(0));
  EXPECT_TRUE(bitmap.empty());
}

TEST(RenderWorkerTileTransportTest, MetadataOnlyNeedsNoPayloadWork) {
  std::shared_ptr<const svg::RendererTextureSnapshot> texture;
  svg::RendererBitmap bitmap;
  EXPECT_TRUE(CanPresentTilePayload(false, bitmap, texture, {}));
  EXPECT_THAT(texture, ::testing::Eq(nullptr));
  EXPECT_TRUE(bitmap.empty());
}

TEST(RenderWorkerPresentationPolicyTest, CpuPresentationSkipsRedundantSnapshotWhenTilesExist) {
  const PresentationSnapshotPlan plan = ChoosePresentationSnapshotPlan(
      /*hasCompositedPreview=*/true, /*fullCanvasPresentationAllowed=*/false,
      /*requiresTextureSnapshotPresentation=*/false,
      /*captureCpuSnapshot=*/false);

  EXPECT_FALSE(plan.captureCpuSnapshot);
  EXPECT_FALSE(plan.captureTextureSnapshot);
}

TEST(RenderWorkerPresentationPolicyTest, CpuPresentationHonorsExplicitSnapshotRequestWithTiles) {
  const PresentationSnapshotPlan plan = ChoosePresentationSnapshotPlan(
      /*hasCompositedPreview=*/true, /*fullCanvasPresentationAllowed=*/false,
      /*requiresTextureSnapshotPresentation=*/false,
      /*captureCpuSnapshot=*/true);

  EXPECT_TRUE(plan.captureCpuSnapshot)
      << "Replay harnesses and goldens read RenderResult::bitmap directly, so the "
         "composited-preview readback optimization must not drop an explicit CPU snapshot request";
  EXPECT_FALSE(plan.captureTextureSnapshot);
}

TEST(RenderWorkerPresentationPolicyTest, CpuPresentationCapturesFallbackWhenTilesAreMissing) {
  const PresentationSnapshotPlan plan = ChoosePresentationSnapshotPlan(
      /*hasCompositedPreview=*/false, /*fullCanvasPresentationAllowed=*/true,
      /*requiresTextureSnapshotPresentation=*/false,
      /*captureCpuSnapshot=*/false);

  EXPECT_TRUE(plan.captureCpuSnapshot);
  EXPECT_FALSE(plan.captureTextureSnapshot);
}

class GeodeSplashReplacementTest : public ::testing::TestWithParam<bool> {};

TEST_P(GeodeSplashReplacementTest, PublishesTilesAfterDocumentReplacement) {
  svg::Renderer renderer;
  if (!renderer.requiresTextureSnapshotPresentation()) {
    GTEST_SKIP() << "Geode texture presentation is unavailable in this configuration";
  }
  const donner::tests::RequiredRunfile source =
      donner::tests::ReadRequiredRunfile("geode_splash.svg");
  DONNER_REQUIRE_RUNFILE(source);
  svg::SVGDocument welcome = ParseFullSvgDocument(
      R"(<svg xmlns="http://www.w3.org/2000/svg" width="640" height="400"><rect width="640" height="400"/></svg>)");
  welcome.setCanvasSize(640, 400);
  svg::SVGDocument splash = ParseFullSvgDocument(source.contents);
  splash.setCanvasSize(1536, 1024);

  RenderWorker renderWorker;
  RenderRequest initial(renderer, welcome);
  initial.version = 1;
  initial.documentGeneration = 1;
  renderWorker.requestRender(initial);
  ASSERT_THAT(WaitForRenderResult(renderWorker), ::testing::Optional(::testing::_));

  if (GetParam()) {
    // The preview never finishes on its own, so it is still running when it is cancelled below.
    renderWorker.setSampleThumbnailRenderDelayForTesting(tests::kUnelapsedDelay);
    SampleThumbnailRenderRequest preview{
        .kind = AuxiliaryPreviewKind::FontFamily,
        .key = 1,
        .source =
            R"(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 196 24"><text x="1" y="18">Preview</text></svg>)",
        .dimensions = Vector2i(196, 24),
        .nativeRenderer = &renderer,
    };
    ASSERT_TRUE(renderWorker.requestSampleThumbnail(std::move(preview)));
    EXPECT_TRUE(WaitUntil([&] { return renderWorker.sampleThumbnailRenderStats().started > 0; }))
        << "the preview never started";
    renderWorker.cancelSampleThumbnailWork();
  }

  RenderRequest replacement(renderer, splash);
  replacement.version = 2;
  replacement.documentGeneration = 2;
  renderWorker.requestRender(replacement);
  const auto result = WaitForRenderResult(renderWorker);
  ASSERT_THAT(result, ::testing::Optional(::testing::_));
  ASSERT_THAT(result->compositedPreview, ::testing::Optional(::testing::_));
  EXPECT_THAT(result->compositedPreview->tiles, ::testing::Not(::testing::IsEmpty()));
}

INSTANTIATE_TEST_SUITE_P(WithoutAndWithCancelledPreview, GeodeSplashReplacementTest,
                         ::testing::Values(false, true));

/// Renders a 64x64 document through one worker, one version per call.
class EmptyFrameWorker {
public:
  EmptyFrameWorker(std::string_view contents, RenderWorkerOptions options)
      : document_(svg::instantiateSubtree(contents, {}, Vector2i(64, 64))), worker_(options) {}

  svg::SVGElement element(std::string_view selector) {
    return document_.querySelector(selector).value();
  }

  RenderResult render(Entity selectedEntity = entt::null) {
    RenderRequest request(renderer_, document_);
    request.version = ++version_;
    request.documentGeneration = 1;
    request.selectedEntity = selectedEntity;
    return finish(request);
  }

  /// Renders a step of an active drag that moved \p entity by \p x. Such a frame composes the
  /// renderer's main frame only if \p capture asks for its pixels.
  RenderResult renderDrag(Entity entity, double x, bool capture) {
    RenderRequest request(renderer_, document_);
    request.version = ++version_;
    request.documentGeneration = 1;
    request.selectedEntity = entity;
    request.dragPreview = RenderRequest::DragPreview{
        .entity = entity,
        .interactionKind = svg::compositor::InteractionHint::ActiveDrag,
        .translation = Vector2d(x, 0.0),
        .dragGeneration = 1u,
    };
    request.captureCpuSnapshot = capture;
    return finish(request);
  }

private:
  RenderResult finish(const RenderRequest& request) {
    worker_.requestRender(request);
    std::optional<RenderResult> result = WaitForRenderResult(worker_);
    EXPECT_TRUE(result.has_value()) << "the worker must finish the render";
    return std::move(result).value_or(RenderResult());
  }

  svg::SVGDocument document_;
  svg::Renderer renderer_;
  RenderWorker worker_;
  std::uint64_t version_ = 0;
};

/// Describes the preview of \p result for a matcher's failure message.
std::string DescribePreview(const RenderResult& result) {
  if (!result.compositedPreview) {
    return "which has no preview";
  }
  std::string description = std::format("whose preview has completeWithoutTiles={} and tiles",
                                        result.compositedPreview->completeWithoutTiles);
  for (const auto& tile : result.compositedPreview->tiles) {
    description += std::format(" {} ({}x{} px, payload={})", tile.id, tile.bitmapDimsPx.x,
                               tile.bitmapDimsPx.y, HasPresentationPayload(tile));
  }
  return description;
}

/// Matches a result that presents tiles, at least one of which carries its pixels.
MATCHER(PresentsTilesWithPixels, "") {
  *result_listener << DescribePreview(arg);
  return arg.compositedPreview && !arg.compositedPreview->completeWithoutTiles &&
         std::ranges::any_of(arg.compositedPreview->tiles,
                             [](const auto& tile) { return HasPresentationPayload(tile); });
}

/// Matches a result that presents a complete frame in which nothing is painted.
MATCHER(PresentsEmptyFrame, "") {
  *result_listener << DescribePreview(arg);
  return arg.compositedPreview && arg.compositedPreview->completeWithoutTiles &&
         arg.compositedPreview->tiles.empty() && arg.compositedPreview->valid() &&
         !arg.workerTiming.nothingToPresent;
}

TEST_P(RenderWorkerModeTest, DocumentThatPaintsNothingIsACompleteFrameWithoutTiles) {
  // The rectangle is painted alone, or in a compositor layer of its own. Artwork outside the canvas
  // before the layer keeps the root element from getting a transparent tile.
  constexpr std::string_view kDocuments[] = {
      R"(<rect id="target" width="24" height="20" fill="red"/>)",
      R"(<rect x="-900" width="10" height="10"/>
          <rect id="target" width="24" height="20" fill="red" opacity="0.5"/>)",
      R"svg(<filter id="f"><feOffset dx="0"/></filter><rect x="-900" width="10" height="10"/>
          <rect id="target" width="24" height="20" fill="red" filter="url(#f)"/>)svg",
      R"(<rect x="-900" width="10" height="10"/><g style="isolation: isolate">
          <rect id="target" width="24" height="20" fill="red"/></g>)",
  };
  for (const std::string_view contents : kDocuments) {
    SCOPED_TRACE(contents);
    EmptyFrameWorker worker(contents, workerOptions());
    svg::SVGElement target = worker.element("#target");
    EXPECT_THAT(worker.render(), PresentsTilesWithPixels());

    target.setAttribute("x", "5000");
    EXPECT_THAT(worker.render(), PresentsEmptyFrame());

    // The presenter dropped its textures, so the tiles must carry their pixels again.
    target.setAttribute("x", "8");
    EXPECT_THAT(worker.render(), PresentsTilesWithPixels());
  }
}

// A drag step may skip the main compose, which leaves the old artwork in the main frame. An empty
// step must not use that frame, and a later capture must compose it again. The child of a group
// with opacity has no layer of its own during the drag, so nothing is left to draw once it is
// outside.
TEST_P(RenderWorkerModeTest, EmptyDragStepWithoutMainComposeDoesNotUseTheOldMainFrame) {
  EmptyFrameWorker worker(
      R"(<rect x="-900" width="10" height="10"/>
          <g opacity="0.6"><rect id="target" width="24" height="20" fill="red"/></g>)",
      workerOptions());
  svg::SVGElement target = worker.element("#target");
  const auto dragTo = [&](double x, bool capture) {
    SetGraphicsElementTranslation(target, Vector2d(x, 0.0));
    return worker.renderDrag(target.entity(), x, capture);
  };
  ASSERT_THAT(dragTo(0.0, false), PresentsTilesWithPixels());
  const RenderResult visible = dragTo(0.0, true);
  ASSERT_THAT(visible, PresentsTilesWithPixels());
  ASSERT_THAT(visible.bitmap.dimensions, ::testing::Eq(Vector2i(64, 64)));
  svg::RendererBitmap transparent = visible.bitmap;
  std::ranges::fill(transparent.pixels, std::uint8_t{0});
  svg::RendererBitmap artwork = transparent;
  const bool premultiplied = artwork.alphaType == svg::AlphaType::Premultiplied;
  for (std::size_t y = 0; y < 20; ++y) {
    for (std::size_t x = 0; x < 24; ++x) {
      const std::size_t pixel = y * artwork.rowBytes + x * 4;
      artwork.pixels[pixel] = premultiplied ? 153 : 255;  // Red with opacity 0.6.
      artwork.pixels[pixel + 3] = 153;
    }
  }
  tests::CompareBitmapToBitmap(visible.bitmap, artwork, "drag_capture_with_artwork",
                               tests::PixelmatchIdentityParams());

  const RenderResult empty = dragTo(5000.0, false);
  ASSERT_THAT(empty, PresentsEmptyFrame());
  EXPECT_EQ(empty.compositorFrameStats.mainComposeCount, 0);
  EXPECT_TRUE(empty.bitmap.empty());

  const RenderResult captured = dragTo(5000.0, true);
  ASSERT_THAT(captured, PresentsEmptyFrame());
  EXPECT_EQ(captured.compositorFrameStats.mainComposeCount, 1);
  tests::CompareBitmapToBitmap(captured.bitmap, transparent, "drag_capture_without_artwork",
                               tests::PixelmatchIdentityParams());
}

TEST_P(RenderWorkerModeTest, SelectedGroupWithoutChildrenIsACompleteFrameWithoutTiles) {
  EmptyFrameWorker worker(
      R"(<rect x="-900" width="10" height="10"/>
          <g id="group"><rect id="target" width="24" height="20" fill="red"/></g>)",
      workerOptions());
  svg::SVGElement group = worker.element("#group");
  EXPECT_THAT(worker.render(group.entity()), PresentsTilesWithPixels());

  worker.element("#target").remove();
  EXPECT_THAT(worker.render(group.entity()), PresentsEmptyFrame());
}

TEST(RenderWorkerPresentationPolicyTest, OnlyTilesWithoutSizePaintNothing) {
  using svg::compositor::CompositorTile;
  const CompositorTile offCanvasLayer{.tileId = 1};
  // A tile whose payload was not handed over keeps the dimensions of its raster.
  const CompositorTile lostPayload{.tileId = 2, .bitmapDims = Vector2i(40, 24)};

  EXPECT_TRUE(CompositorTilesPaintNothing({}));
  EXPECT_TRUE(CompositorTilesPaintNothing(std::vector{offCanvasLayer, offCanvasLayer}));
  EXPECT_FALSE(CompositorTilesPaintNothing(std::vector{lostPayload}));
  EXPECT_FALSE(CompositorTilesPaintNothing(std::vector{offCanvasLayer, lostPayload}));
}

TEST(RenderWorkerPresentationPolicyTest, MissingTilesCaptureNothingWhenFullCanvasIsForbidden) {
  for (const bool requiresTexture : {false, true}) {
    for (const bool captureCpuSnapshot : {false, true}) {
      SCOPED_TRACE(::testing::Message() << "requiresTexture=" << requiresTexture
                                        << " captureCpuSnapshot=" << captureCpuSnapshot);
      const PresentationSnapshotPlan plan = ChoosePresentationSnapshotPlan(
          /*hasCompositedPreview=*/false, /*fullCanvasPresentationAllowed=*/false, requiresTexture,
          captureCpuSnapshot);

      EXPECT_FALSE(plan.captureCpuSnapshot)
          << "With compositing on and no tiles, the renderer's frame is either an earlier one or "
             "composed from the missing tiles; it may neither be presented nor handed out as a "
             "capture";
      EXPECT_FALSE(plan.captureTextureSnapshot);
    }
  }
}

TEST_P(RenderWorkerModeTest, GeometryOverlayForcesFlatFrameThenRepromotesSelectionWhenDisabled) {
  svg::SVGDocument document = svg::instantiateSubtree(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 64 64">
      <rect id="target" x="8" y="8" width="24" height="20" fill="red"/>
      <rect x="40" y="40" width="12" height="12" fill="blue"/>
    </svg>
  )svg");
  document.setCanvasSize(64, 64);
  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());
  const Entity entity = target->entity();

  svg::Renderer renderer;
  renderer.setDebugGeometryOverlay(true);
  const bool geometryOverlaySupported = renderer.debugGeometryOverlay();
  renderer.setDebugGeometryOverlay(false);
  RenderWorker renderWorker(workerOptions());
  const auto renderSelected = [&](std::uint64_t version) {
    RenderRequest request(renderer, document);
    request.version = version;
    request.documentGeneration = 1;
    request.selectedEntity = entity;
    renderWorker.requestRender(request);
    return WaitForRenderResult(renderWorker);
  };

  ASSERT_TRUE(renderSelected(1).has_value());
  ASSERT_EQ(renderWorker.workerCompositorEntity(), entity);
  ASSERT_GT(renderWorker.compositorState().activeHintsCount, 0u);

  renderWorker.setGeometryDebugOverlayEnabled(true);
  const std::optional<RenderResult> firstDebugResult = renderSelected(2);
  ASSERT_TRUE(firstDebugResult.has_value());

  if (!geometryOverlaySupported) {
    EXPECT_EQ(renderWorker.workerCompositorEntity(), entity);
    EXPECT_GT(renderWorker.compositorState().activeHintsCount, 0u)
        << "An unsupported geometry-overlay request must not disable normal selection prewarm";
    EXPECT_EQ(renderWorker.compositorResetCountForTesting(), 0u);
    return;
  }

  ASSERT_TRUE(firstDebugResult->compositedPreview.has_value());
  ASSERT_EQ(firstDebugResult->compositedPreview->tiles.size(), 1u);
  EXPECT_EQ(firstDebugResult->compositedPreview->tiles.front().id, "geometry-debug-flat");
  EXPECT_NE(firstDebugResult->compositedPreview->tiles.front().id, "full-canvas");

  const auto state = renderWorker.compositorState();
  EXPECT_TRUE(renderWorker.workerCompositorEntity() == entt::null);
  EXPECT_EQ(state.activeHintsCount, 0u);
  EXPECT_EQ(state.layerCount, 0u);
  EXPECT_FALSE(state.splitPathActive);
  EXPECT_FALSE(state.firstFrameWarmupPending);
  const std::uint64_t resetCountAfterEnable = renderWorker.compositorResetCountForTesting();
  EXPECT_EQ(resetCountAfterEnable, 1u);

  const std::optional<RenderResult> consecutiveDebugResult = renderSelected(3);
  ASSERT_TRUE(consecutiveDebugResult.has_value());
  ASSERT_TRUE(consecutiveDebugResult->compositedPreview.has_value());
  ASSERT_EQ(consecutiveDebugResult->compositedPreview->tiles.size(), 1u);
  EXPECT_EQ(consecutiveDebugResult->compositedPreview->tiles.front().id, "geometry-debug-flat");
  EXPECT_NE(consecutiveDebugResult->compositedPreview->tiles.front().id, "full-canvas");
  const auto consecutiveDebugState = renderWorker.compositorState();
  EXPECT_TRUE(renderWorker.workerCompositorEntity() == entt::null);
  EXPECT_EQ(consecutiveDebugState.activeHintsCount, 0u);
  EXPECT_EQ(consecutiveDebugState.layerCount, 0u);
  EXPECT_FALSE(consecutiveDebugState.firstFrameWarmupPending);
  EXPECT_EQ(renderWorker.compositorResetCountForTesting(), resetCountAfterEnable)
      << "A steady geometry-debug frame must not reset empty compositor state again";

  renderWorker.setGeometryDebugOverlayEnabled(false);
  ASSERT_TRUE(renderSelected(4).has_value());
  const auto restoredState = renderWorker.compositorState();
  EXPECT_EQ(renderWorker.workerCompositorEntity(), entity);
  EXPECT_GT(restoredState.activeHintsCount, 0u)
      << "Disabling geometry debug must restore selection prewarm on the next frame";
  EXPECT_GT(restoredState.layerCount, 0u);
  EXPECT_EQ(renderWorker.compositorResetCountForTesting(), resetCountAfterEnable + 1u);
}

#if DONNER_THREADING_ENABLED
TEST(RenderWorkerTest, StagedDocumentEntersConcurrentModeBeforeWorkerHandoff) {
  svg::Renderer renderer;
  RenderWorker renderWorker;

  svg::SVGDocument blockingDocument = svg::instantiateSubtree(
      R"(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 8 8"><rect width="8" height="8"/></svg>)");
  blockingDocument.setCanvasSize(8, 8);
  blockingDocument.setThreadingMode(svg::ThreadingMode::ConcurrentDom);
  std::optional<svg::DocumentReadAccess> blockingAccess;
  blockingAccess.emplace(blockingDocument.readAccess());

  RenderRequest blockingRequest(renderer, blockingDocument);
  blockingRequest.version = 1;
  renderWorker.requestRender(blockingRequest);
  ASSERT_TRUE(WaitUntil([&] {
    return renderWorker.hasRenderInFlightForTesting() && !renderWorker.hasPendingRenderForTesting();
  }));

  svg::SVGDocument stagedDocument = svg::instantiateSubtree(
      R"(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 8 8"><circle cx="4" cy="4" r="3"/></svg>)");
  stagedDocument.setCanvasSize(8, 8);
  ASSERT_EQ(stagedDocument.threadingMode(), svg::ThreadingMode::SingleThreaded);

  RenderRequest stagedRequest(renderer, stagedDocument);
  stagedRequest.version = 2;
  renderWorker.requestRender(stagedRequest);
  EXPECT_EQ(stagedDocument.threadingMode(), svg::ThreadingMode::ConcurrentDom);

  blockingAccess.reset();
  const std::optional<RenderResult> result = WaitForRenderResult(renderWorker);
  ASSERT_TRUE(result.has_value());
  EXPECT_EQ(result->version, 2u);
}

#endif  // DONNER_THREADING_ENABLED

/// The worker's GPU-wait failure record is read by an edge-triggered
/// publisher, so its generation is the whole contract: device loss is sticky
/// and every later frame re-reports it, and a generation that moved each time
/// would republish the same failure for the rest of the session.
TEST(RenderWorkerGpuWaitFailureTest, RepeatedIdenticalLossBumpsTheGenerationOnce) {
  RenderWorker renderWorker({.startMode = RenderWorkerStartMode::Deferred});

  EXPECT_FALSE(renderWorker.gpuWaitFailure().deviceLost);
  EXPECT_EQ(renderWorker.gpuWaitFailure().generation, 0u);

  renderWorker.noteGpuWaitOutcomeForTesting(svg::RendererReadbackStats{});
  EXPECT_EQ(renderWorker.gpuWaitFailure().generation, 0u)
      << "a healthy frame must not manufacture a failure to publish";

  svg::RendererReadbackStats lost;
  lost.deviceLost = true;
  lost.timedOutWaitSite = svg::GpuWaitTimeoutSite::ReadbackMap;
  lost.timedOutWaitMs = 10000;
  renderWorker.noteGpuWaitOutcomeForTesting(lost);

  const RenderWorker::GpuWaitFailure declared = renderWorker.gpuWaitFailure();
  EXPECT_TRUE(declared.deviceLost);
  EXPECT_EQ(declared.timedOutWaitSite, svg::GpuWaitTimeoutSite::ReadbackMap);
  EXPECT_EQ(declared.timedOutWaitMs, 10000);
  EXPECT_EQ(declared.generation, 1u);

  for (int frame = 0; frame < 5; ++frame) {
    renderWorker.noteGpuWaitOutcomeForTesting(lost);
  }
  EXPECT_EQ(renderWorker.gpuWaitFailure().generation, 1u)
      << "the same sticky loss must be reported once, not once per frame";

  // A different outcome is a different failure and has to reach the page.
  svg::RendererReadbackStats escalated = lost;
  escalated.timedOutWaitSite = svg::GpuWaitTimeoutSite::QueueIdle;
  renderWorker.noteGpuWaitOutcomeForTesting(escalated);
  EXPECT_EQ(renderWorker.gpuWaitFailure().generation, 2u);
  EXPECT_EQ(renderWorker.gpuWaitFailure().timedOutWaitSite, svg::GpuWaitTimeoutSite::QueueIdle);
}

TEST_P(RenderWorkerModeTest, CompositedRenderingModesProduceIdenticalPixels) {
  // One entity per isolation signal class: a filter (stays composited in
  // FilterOnly), an opacity group (inline in FilterOnly), and a plain rect.
  svg::SVGDocument document = svg::instantiateSubtree(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 64 64">
      <defs>
        <filter id="blur"><feGaussianBlur stdDeviation="1.5"/></filter>
      </defs>
      <rect x="4" y="4" width="20" height="20" fill="red" filter="url(#blur)"/>
      <g opacity="0.5">
        <rect x="30" y="8" width="16" height="16" fill="green"/>
        <rect x="34" y="12" width="10" height="10" fill="purple" filter="url(#blur)"/>
        <rect x="38" y="16" width="16" height="16" fill="blue"/>
      </g>
      <rect x="10" y="44" width="12" height="12" fill="black"/>
    </svg>
  )svg");
  // The filter NESTED inside the opacity group, with in-group siblings before
  // and after it, is the sharp case: FilterOnly must not extract it (the
  // inline group's isolation would be split - trailing siblings re-enter at
  // full alpha and the tile blit resets paint), so it renders inline and the
  // pixels stay identical across all three modes.
  document.setCanvasSize(64, 64);

  svg::Renderer renderer;
  RenderWorker renderWorker(workerOptions());
  std::uint64_t version = 0;
  const auto renderAndCapture = [&]() -> std::optional<RenderResult> {
    RenderRequest request(renderer, document);
    request.version = ++version;
    request.documentGeneration = 1;
    request.captureCpuSnapshot = true;
    renderWorker.requestRender(request);
    return WaitForRenderResult(renderWorker);
  };

  const std::optional<RenderResult> onResult = renderAndCapture();
  ASSERT_TRUE(onResult.has_value());
  ASSERT_TRUE(onResult->compositedPreview.has_value());
  EXPECT_FALSE(ContainsFullCanvasTile(*onResult));
  const svg::RendererBitmap onPixels = FullCanvasPixels(*onResult);
  ASSERT_FALSE(onPixels.empty());
  EXPECT_EQ(renderWorker.compositorReconstructCountForTesting(), 1u);

  renderWorker.setCompositedRenderingMode(CompositedRenderingMode::FilterOnly);
  const std::optional<RenderResult> filterOnlyResult = renderAndCapture();
  ASSERT_TRUE(filterOnlyResult.has_value());
  ASSERT_TRUE(filterOnlyResult->compositedPreview.has_value());
  EXPECT_FALSE(ContainsFullCanvasTile(*filterOnlyResult));
  const svg::RendererBitmap filterOnlyPixels = FullCanvasPixels(*filterOnlyResult);
  ASSERT_FALSE(filterOnlyPixels.empty());
  EXPECT_EQ(renderWorker.compositorReconstructCountForTesting(), 2u)
      << "A mode change between composited modes must reconstruct the controller";
  ASSERT_EQ(filterOnlyPixels.dimensions, onPixels.dimensions);
  EXPECT_TRUE(filterOnlyPixels.pixels == onPixels.pixels)
      << "FilterOnly must render pixel-identically to full compositing";

  renderWorker.setCompositedRenderingMode(CompositedRenderingMode::Off);
  const std::optional<RenderResult> offResult = renderAndCapture();
  ASSERT_TRUE(offResult.has_value());
  EXPECT_TRUE(ContainsFullCanvasTile(*offResult));
  const svg::RendererBitmap offPixels = FullCanvasPixels(*offResult);
  ASSERT_FALSE(offPixels.empty());
  const auto offState = renderWorker.compositorState();
  EXPECT_EQ(offState.activeHintsCount, 0u);
  EXPECT_EQ(offState.layerCount, 0u);
  ASSERT_EQ(offPixels.dimensions, onPixels.dimensions);
  EXPECT_TRUE(offPixels.pixels == onPixels.pixels)
      << "The direct (no compositor) path must render pixel-identically to full compositing";

  renderWorker.setCompositedRenderingMode(CompositedRenderingMode::On);
  const std::optional<RenderResult> restoredResult = renderAndCapture();
  ASSERT_TRUE(restoredResult.has_value());
  ASSERT_TRUE(restoredResult->compositedPreview.has_value());
  EXPECT_FALSE(ContainsFullCanvasTile(*restoredResult));
  const svg::RendererBitmap restoredPixels = FullCanvasPixels(*restoredResult);
  ASSERT_FALSE(restoredPixels.empty());
  EXPECT_EQ(renderWorker.compositorReconstructCountForTesting(), 3u)
      << "Leaving Off must reconstruct the controller";
  ASSERT_EQ(restoredPixels.dimensions, onPixels.dimensions);
  EXPECT_TRUE(restoredPixels.pixels == onPixels.pixels)
      << "Returning to full compositing must restore the original output";
}

// The editor presents every frame from the compositor. An image there is placed in, and clipped
// to, its viewport as a direct render places it.
TEST_P(RenderWorkerModeTest, PresentedFramePlacesAnImageAsADirectRender) {
  svg::SVGDocument document = svg::instantiateSubtree(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 64 64">
      <rect width="64" height="64" fill="#eee"/>
      <image x="8" y="20" width="40" height="16" image-rendering="pixelated"
             href="data:image/png;base64,iVBORw0KGgoAAAANSUhEUgAAAAMAAAACCAYAAACddGYaAAAAI0lEQVR42mP438Dwn2HB/wMaJwIaGE5oLPj//z+DAwMDw38Ari8MarxRuBEAAAAASUVORK5CYII="/>
    </svg>
  )svg");
  document.setCanvasSize(64, 64);

  svg::Renderer renderer;
  RenderWorker renderWorker(workerOptions());
  RenderRequest request(renderer, document);
  request.version = 1;
  request.documentGeneration = 1;
  request.captureCpuSnapshot = true;
  renderWorker.requestRender(request);
  const std::optional<RenderResult> result = WaitForRenderResult(renderWorker);
  ASSERT_TRUE(result.has_value());
  const svg::RendererBitmap presented = FullCanvasPixels(*result);
  ASSERT_FALSE(presented.empty());

  svg::Renderer referenceRenderer;
  {
    svg::DocumentWriteAccess access = document.writeAccess();
    referenceRenderer.draw(document);
  }
  tests::CompareBitmapToBitmap(presented, referenceRenderer.takeSnapshot(), "presented_image",
                               tests::PixelmatchIdentityParams());
}

TEST_P(RenderWorkerModeTest, FilterOnlyRestrictsMandatoryHintsButKeepsSelectionLayer) {
  svg::SVGDocument document = svg::instantiateSubtree(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 64 64">
      <defs>
        <filter id="blur"><feGaussianBlur stdDeviation="1.5"/></filter>
      </defs>
      <rect id="filtered" x="4" y="4" width="20" height="20" fill="red"
            filter="url(#blur)"/>
      <g opacity="0.5">
        <rect x="30" y="8" width="16" height="16" fill="green"/>
        <rect x="38" y="16" width="16" height="16" fill="blue"/>
      </g>
      <rect id="target" x="10" y="44" width="12" height="12" fill="black"/>
    </svg>
  )svg");
  document.setCanvasSize(64, 64);
  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());
  const Entity entity = target->entity();
  auto filtered = document.querySelector("#filtered");
  ASSERT_TRUE(filtered.has_value());
  const Entity filteredEntity = filtered->entity();

  svg::Renderer renderer;
  RenderWorker renderWorker(workerOptions());
  std::uint64_t version = 0;
  const auto renderSelected = [&]() {
    RenderRequest request(renderer, document);
    request.version = ++version;
    request.documentGeneration = 1;
    request.selectedEntity = entity;
    renderWorker.requestRender(request);
    return WaitForRenderResult(renderWorker);
  };

  // `activeHintsCount` counts editor-explicit `promoteEntity` hints only;
  // mandatory (detector) promotions are observed through `layerCount`.
  ASSERT_TRUE(renderSelected().has_value());
  EXPECT_EQ(renderWorker.workerCompositorEntity(), entity);
  const auto onState = renderWorker.compositorState();
  EXPECT_EQ(onState.activeHintsCount, 1u) << "The selection promotion must take";
  EXPECT_GE(onState.layerCount, 2u)
      << "Full compositing promotes at least the filter subtree and the selection";

  renderWorker.setCompositedRenderingMode(CompositedRenderingMode::FilterOnly);
  const std::optional<RenderResult> filterOnlyResult = renderSelected();
  ASSERT_TRUE(filterOnlyResult.has_value());
  EXPECT_EQ(renderWorker.workerCompositorEntity(), entity)
      << "FilterOnly must preserve the editor's structural selection layer";
  const auto filterOnlyState = renderWorker.compositorState();
  EXPECT_EQ(filterOnlyState.activeHintsCount, 1u)
      << "FilterOnly keeps the selected entity explicitly promoted";
  EXPECT_EQ(filterOnlyState.layerCount, 2u)
      << "FilterOnly keeps the filter subtree and selection separate, without opacity or "
         "complexity-bucket layers";
  ASSERT_TRUE(filterOnlyResult->compositedPreview.has_value());
  EXPECT_FALSE(ContainsFullCanvasTile(*filterOnlyResult));
  EXPECT_NE(FindLayerTile(*filterOnlyResult, filteredEntity), nullptr)
      << "FilterOnly must publish the isolated filter layer, not hide it behind a full-canvas "
         "presentation";
  EXPECT_NE(FindLayerTile(*filterOnlyResult, entity), nullptr)
      << "FilterOnly must publish the selected entity as its own editor layer";

  renderWorker.setCompositedRenderingMode(CompositedRenderingMode::Off);
  ASSERT_TRUE(renderSelected().has_value());
  EXPECT_TRUE(renderWorker.workerCompositorEntity() == entt::null);
  const auto offState = renderWorker.compositorState();
  EXPECT_EQ(offState.activeHintsCount, 0u);
  EXPECT_EQ(offState.layerCount, 0u);
}

TEST(RenderWorkerE2ETest, FilterOnlyPublishesSplashBlurGroupsAsSeparateLayers) {
  const donner::tests::RequiredRunfile splashFile =
      donner::tests::ReadRequiredRunfile("donner_splash.svg");
  DONNER_REQUIRE_RUNFILE(splashFile);

  svg::SVGDocument document = ParseFullSvgDocument(splashFile.contents);
  document.setCanvasSize(892, 512);
  const std::array<std::string_view, 3> filterSelectors = {
      "#Lightning_glow_dark",
      "#Lightning_glow_bright",
      "#Big_lightning_glow",
  };
  std::array<Entity, 3> filterEntities;
  for (std::size_t i = 0; i < filterSelectors.size(); ++i) {
    auto element = document.querySelector(filterSelectors[i]);
    ASSERT_TRUE(element.has_value()) << filterSelectors[i];
    filterEntities[i] = element->entity();
  }

  svg::Renderer renderer;
  RenderWorker renderWorker;
  renderWorker.setCompositedRenderingMode(CompositedRenderingMode::FilterOnly);

  RenderRequest request(renderer, document);
  request.version = 1;
  request.documentGeneration = 1;
  renderWorker.requestRender(request);
  const std::optional<RenderResult> result = WaitForRenderResult(renderWorker);

  ASSERT_TRUE(result.has_value());
  ASSERT_TRUE(result->compositedPreview.has_value());
  EXPECT_FALSE(ContainsFullCanvasTile(*result));
  for (std::size_t i = 0; i < filterSelectors.size(); ++i) {
    EXPECT_NE(FindLayerTile(*result, filterEntities[i]), nullptr)
        << filterSelectors[i] << " must remain an isolated presented layer in FilterOnly mode";
  }
}

TEST_P(RenderWorkerModeTest, FilterOnlyPublishesNewFilterLayerOnFirstFilteredFrame) {
  svg::SVGDocument document = svg::instantiateSubtree(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 64 64">
      <defs><filter id="blur"><feGaussianBlur stdDeviation="2"/></filter></defs>
      <rect id="target" x="8" y="8" width="24" height="24" fill="red"/>
    </svg>
  )svg");
  document.setCanvasSize(64, 64);
  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());
  const Entity targetEntity = target->entity();

  svg::Renderer renderer;
  RenderWorker renderWorker(workerOptions());
  renderWorker.setCompositedRenderingMode(CompositedRenderingMode::FilterOnly);
  const auto render = [&](std::uint64_t version) {
    RenderRequest request(renderer, document);
    request.version = version;
    request.documentGeneration = 1;
    renderWorker.requestRender(request);
    return WaitForRenderResult(renderWorker);
  };

  const std::optional<RenderResult> before = render(1);
  ASSERT_TRUE(before.has_value());
  EXPECT_FALSE(ContainsFullCanvasTile(*before));
  EXPECT_EQ(FindLayerTile(*before, targetEntity), nullptr);

  AsGraphicsElement(*target).setStyle("filter:url(#blur)");
  const std::optional<RenderResult> after = render(2);
  ASSERT_TRUE(after.has_value());
  EXPECT_FALSE(ContainsFullCanvasTile(*after));
  EXPECT_NE(FindLayerTile(*after, targetEntity), nullptr)
      << "The first frame after adding a filter must reconcile against the prepared render tree "
         "and publish the new filter layer";
}

TEST_P(RenderWorkerModeTest, FilterOnlyColdSelectionDoesNotSplitInlineOpacityAncestor) {
  svg::SVGDocument document = svg::instantiateSubtree(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 64 64">
      <g opacity="0.5">
        <rect x="4" y="4" width="20" height="20" fill="red"/>
        <rect id="target" x="12" y="12" width="20" height="20" fill="green"/>
        <rect x="20" y="20" width="20" height="20" fill="blue"/>
      </g>
    </svg>
  )svg");
  document.setCanvasSize(64, 64);
  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());
  const Entity targetEntity = target->entity();

  svg::Renderer renderer;
  RenderWorker renderWorker(workerOptions());
  const auto renderAndCapture = [&](std::uint64_t version) {
    RenderRequest request(renderer, document);
    request.version = version;
    request.documentGeneration = 1;
    request.selectedEntity = targetEntity;
    request.captureCpuSnapshot = true;
    renderWorker.requestRender(request);
    return WaitForRenderResult(renderWorker);
  };

  renderWorker.setCompositedRenderingMode(CompositedRenderingMode::FilterOnly);
  const std::optional<RenderResult> filterOnly = renderAndCapture(1);
  ASSERT_TRUE(filterOnly.has_value());
  EXPECT_FALSE(ContainsFullCanvasTile(*filterOnly));
  EXPECT_EQ(FindLayerTile(*filterOnly, targetEntity), nullptr)
      << "A selected descendant cannot be extracted from an opacity group that FilterOnly keeps "
         "inline";
  const svg::RendererBitmap filterOnlyPixels = FullCanvasPixels(*filterOnly);
  ASSERT_FALSE(filterOnlyPixels.empty());

  renderWorker.setCompositedRenderingMode(CompositedRenderingMode::Off);
  const std::optional<RenderResult> off = renderAndCapture(2);
  ASSERT_TRUE(off.has_value());
  const svg::RendererBitmap offPixels = FullCanvasPixels(*off);
  ASSERT_EQ(filterOnlyPixels.dimensions, offPixels.dimensions);
  EXPECT_EQ(filterOnlyPixels.pixels, offPixels.pixels)
      << "Refusing the unsafe selection split must preserve the inline opacity group's pixels";
}

TEST_P(RenderWorkerModeTest, FilterOnlyDropsSelectionLayerWhenAncestorBecomesInlineOpacityGroup) {
  svg::SVGDocument document = svg::instantiateSubtree(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 64 64">
      <g id="group">
        <rect x="4" y="4" width="20" height="20" fill="red"/>
        <rect id="target" x="12" y="12" width="20" height="20" fill="green"/>
        <rect x="20" y="20" width="20" height="20" fill="blue"/>
      </g>
    </svg>
  )svg");
  document.setCanvasSize(64, 64);
  auto group = document.querySelector("#group");
  auto target = document.querySelector("#target");
  ASSERT_TRUE(group.has_value());
  ASSERT_TRUE(target.has_value());
  const Entity targetEntity = target->entity();

  svg::Renderer renderer;
  RenderWorker renderWorker(workerOptions());
  renderWorker.setCompositedRenderingMode(CompositedRenderingMode::FilterOnly);
  const auto renderSelected = [&](std::uint64_t version) {
    RenderRequest request(renderer, document);
    request.version = version;
    request.documentGeneration = 1;
    request.selectedEntity = targetEntity;
    renderWorker.requestRender(request);
    return WaitForRenderResult(renderWorker);
  };

  const std::optional<RenderResult> before = renderSelected(1);
  ASSERT_TRUE(before.has_value());
  EXPECT_NE(FindLayerTile(*before, targetEntity), nullptr);

  AsGraphicsElement(*group).setStyle("opacity:0.5");
  const std::optional<RenderResult> after = renderSelected(2);
  ASSERT_TRUE(after.has_value());
  EXPECT_FALSE(ContainsFullCanvasTile(*after));
  EXPECT_EQ(FindLayerTile(*after, targetEntity), nullptr)
      << "The first prepared frame after adding ancestor opacity must fold the selection back "
         "into that inline compositing context";
  EXPECT_TRUE(renderWorker.workerCompositorEntity() == entt::null)
      << "Worker promotion bookkeeping must follow compositor safety demotion";

  AsGraphicsElement(*group).setStyle("");
  const std::optional<RenderResult> restored = renderSelected(3);
  ASSERT_TRUE(restored.has_value());
  EXPECT_NE(FindLayerTile(*restored, targetEntity), nullptr)
      << "Removing the inline ancestor context must restore the still-selected entity layer";
  EXPECT_EQ(renderWorker.workerCompositorEntity(), targetEntity);
}

TEST_P(RenderWorkerModeTest, FilterOnlyDropsSelectedParentWhenChildBecomesFilterLayer) {
  svg::SVGDocument document = svg::instantiateSubtree(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 64 64">
      <defs><filter id="blur"><feGaussianBlur stdDeviation="2"/></filter></defs>
      <g id="target">
        <rect x="4" y="4" width="20" height="20" fill="red"/>
        <rect id="child" x="20" y="20" width="20" height="20" fill="blue"/>
      </g>
    </svg>
  )svg");
  document.setCanvasSize(64, 64);
  auto target = document.querySelector("#target");
  auto child = document.querySelector("#child");
  ASSERT_TRUE(target.has_value());
  ASSERT_TRUE(child.has_value());
  const Entity targetEntity = target->entity();
  const Entity childEntity = child->entity();

  svg::Renderer renderer;
  RenderWorker renderWorker(workerOptions());
  renderWorker.setCompositedRenderingMode(CompositedRenderingMode::FilterOnly);
  const auto renderSelected = [&](std::uint64_t version) {
    RenderRequest request(renderer, document);
    request.version = version;
    request.documentGeneration = 1;
    request.selectedEntity = targetEntity;
    renderWorker.requestRender(request);
    return WaitForRenderResult(renderWorker);
  };

  const std::optional<RenderResult> before = renderSelected(1);
  ASSERT_TRUE(before.has_value());
  EXPECT_NE(FindLayerTile(*before, targetEntity), nullptr);

  AsGraphicsElement(*child).setStyle("filter:url(#blur)");
  const std::optional<RenderResult> after = renderSelected(2);
  ASSERT_TRUE(after.has_value());
  EXPECT_FALSE(ContainsFullCanvasTile(*after));
  EXPECT_EQ(FindLayerTile(*after, targetEntity), nullptr)
      << "A selected parent must not overlap a newly mandatory descendant layer";
  EXPECT_NE(FindLayerTile(*after, childEntity), nullptr)
      << "The new filter descendant must own its isolated layer on the first changed frame";
  EXPECT_TRUE(renderWorker.workerCompositorEntity() == entt::null);
}

TEST_P(RenderWorkerModeTest, OnDropsSelectionLayerWhenAncestorBecomesCompositingGroup) {
  svg::SVGDocument document = svg::instantiateSubtree(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 64 64">
      <g id="group">
        <rect x="4" y="4" width="20" height="20" fill="red"/>
        <rect id="target" x="20" y="20" width="20" height="20" fill="blue"/>
      </g>
    </svg>
  )svg");
  document.setCanvasSize(64, 64);
  auto group = document.querySelector("#group");
  auto target = document.querySelector("#target");
  ASSERT_TRUE(group.has_value());
  ASSERT_TRUE(target.has_value());
  const Entity targetEntity = target->entity();

  svg::Renderer renderer;
  RenderWorker renderWorker(workerOptions());
  const auto renderSelected = [&](std::uint64_t version) {
    RenderRequest request(renderer, document);
    request.version = version;
    request.documentGeneration = 1;
    request.selectedEntity = targetEntity;
    renderWorker.requestRender(request);
    return WaitForRenderResult(renderWorker);
  };

  const std::optional<RenderResult> before = renderSelected(1);
  ASSERT_TRUE(before.has_value());
  EXPECT_NE(FindLayerTile(*before, targetEntity), nullptr);

  AsGraphicsElement(*group).setStyle("isolation:isolate");
  const std::optional<RenderResult> after = renderSelected(2);
  ASSERT_TRUE(after.has_value());
  EXPECT_FALSE(ContainsFullCanvasTile(*after));
  EXPECT_EQ(FindLayerTile(*after, targetEntity), nullptr)
      << "On must not keep an interaction layer extracted from a newly isolated ancestor";
  EXPECT_TRUE(renderWorker.workerCompositorEntity() == entt::null);
}

#if DONNER_THREADING_ENABLED
TEST(RenderWorkerTest, DeferredStartQueuesWorkAndStartsExactlyOnce) {
  svg::SVGDocument document = svg::instantiateSubtree(
      R"svg(<rect id="rect" x="1" y="1" width="8" height="8" fill="blue" />)svg");
  document.setCanvasSize(16, 16);
  svg::Renderer renderer;
  RenderWorker renderWorker({.startMode = RenderWorkerStartMode::Deferred});

  EXPECT_FALSE(renderWorker.workerStartedForTesting());
  RenderRequest request(renderer, document);
  request.version = 41;
  request.documentGeneration = 1;
  renderWorker.requestRender(request);
  EXPECT_TRUE(renderWorker.isBusy());
  EXPECT_EQ(renderWorker.compositorReconstructCountForTesting(), 0u);
  EXPECT_FALSE(renderWorker.pollResult().has_value());

  renderWorker.start();
  EXPECT_TRUE(renderWorker.workerStartedForTesting());
  renderWorker.start();
  EXPECT_TRUE(renderWorker.workerStartedForTesting());

  const std::optional<RenderResult> result = WaitForRenderResult(renderWorker);
  ASSERT_TRUE(result.has_value());
  EXPECT_EQ(result->version, 41u);
  EXPECT_EQ(renderWorker.compositorReconstructCountForTesting(), 1u);
}

TEST(RenderWorkerTest, ShutdownBeforeDeferredStartCannotRestartWorker) {
  RenderWorker renderWorker({.startMode = RenderWorkerStartMode::Deferred});
  EXPECT_FALSE(renderWorker.workerStartedForTesting());

  renderWorker.shutdown();
  renderWorker.start();

  EXPECT_FALSE(renderWorker.workerStartedForTesting());
  EXPECT_FALSE(renderWorker.isBusy());
}

TEST(RenderWorkerTest, ReplayDocumentHoldAllowsCancellationBeforeDequeue) {
  svg::SVGDocument document =
      svg::instantiateSubtree(R"svg(<rect width="8" height="8" fill="blue"/>)svg");
  document.setCanvasSize(8, 8);
  svg::Renderer renderer;
  RenderWorker renderWorker({.startMode = RenderWorkerStartMode::Deferred});
  renderWorker.setReplayDocumentAccessBlockedForTesting(true);
  renderWorker.requestRender(RenderRequest(renderer, document));
  renderWorker.cancelInFlight();
  renderWorker.start();
  EXPECT_THAT(WaitForNoRenderInFlight(renderWorker), testing::IsTrue());
  EXPECT_THAT(renderWorker.isBusy(), testing::IsFalse());
  EXPECT_THAT(renderWorker.pollResult(), testing::Eq(std::nullopt));
}

TEST(RenderWorkerTest, ReplayDocumentHoldDoesNotBlockAuxiliaryWarmup) {
  RenderWorker renderWorker({.startMode = RenderWorkerStartMode::Deferred});
  renderWorker.setReplayDocumentAccessBlockedForTesting(true);
  renderWorker.stageCompositorWarmupForTesting(true, false);
  renderWorker.start();
  EXPECT_THAT(WaitForNoRenderInFlight(renderWorker), testing::IsTrue());
  EXPECT_THAT(renderWorker.isBusy(), testing::IsFalse());
}

TEST(RenderWorkerTest, ReplayDocumentHoldAllowsShutdown) {
  svg::SVGDocument document =
      svg::instantiateSubtree(R"svg(<rect width="8" height="8" fill="blue"/>)svg");
  document.setCanvasSize(8, 8);
  svg::Renderer renderer;
  RenderWorker renderWorker({.startMode = RenderWorkerStartMode::Deferred});
  renderWorker.setReplayDocumentAccessBlockedForTesting(true);
  renderWorker.requestRender(RenderRequest(renderer, document));
  renderWorker.start();
  renderWorker.shutdown();
  EXPECT_THAT(renderWorker.workerStartedForTesting(), testing::IsFalse());
  EXPECT_THAT(renderWorker.isBusy(), testing::IsFalse());
}

/// The completion barrier is process-wide. Each case turns it off on exit so a failure cannot leave
/// it armed for later cases.
class CompletionBarrierTest : public testing::Test {
protected:
  using Barrier = RenderWorker::CompletionBarrier;

  CompletionBarrierTest() { document_.setCanvasSize(8, 8); }
  ~CompletionBarrierTest() override { (void)RenderWorker::releaseCompletionBarrierForTesting(); }

  static void armBarrier() {
    ASSERT_EQ(RenderWorker::requestCompletionBarrierForTesting(), Barrier::Off);
    RenderWorker::armRequestedCompletionBarrierForTesting();
    ASSERT_EQ(RenderWorker::completionBarrierForTesting(), Barrier::Armed);
  }

  static bool waitForBarrier(Barrier state) {
    return WaitUntil([state] { return RenderWorker::completionBarrierForTesting() == state; });
  }

  RenderRequest request(std::uint64_t version) {
    RenderRequest request(renderer_, document_);
    request.version = version;
    return request;
  }

  svg::SVGDocument document_ =
      svg::instantiateSubtree(R"svg(<rect width="8" height="8" fill="blue"/>)svg");
  svg::Renderer renderer_;
};

TEST_F(CompletionBarrierTest, HoldsAFinishedRenderOnlyOnceArmed) {
  std::atomic<int> wakeCount = 0;
  RenderWorker renderWorker;
  renderWorker.setWakeCallback([&] { ++wakeCount; });

  // Every sample activation arms the barrier; without a request that must change nothing.
  RenderWorker::armRequestedCompletionBarrierForTesting();
  EXPECT_EQ(RenderWorker::completionBarrierForTesting(), Barrier::Off);
  ASSERT_EQ(RenderWorker::requestCompletionBarrierForTesting(), Barrier::Off);
  renderWorker.requestRender(request(1));
  ASSERT_TRUE(WaitForNoRenderInFlight(renderWorker));
  const std::optional<RenderResult> unheld =
      PollForResult([&] { return renderWorker.pollResult(); });
  ASSERT_TRUE(unheld.has_value()) << "A requested barrier holds nothing until it is armed.";
  EXPECT_EQ(unheld->version, 1u);
  // The wake fires after the result is staged; count it before measuring the held render.
  ASSERT_TRUE(WaitUntil([&] { return wakeCount >= 1; }));
  EXPECT_EQ(RenderWorker::completionBarrierForTesting(), Barrier::Requested);

  RenderWorker::armRequestedCompletionBarrierForTesting();
  const int wakesBeforeHold = wakeCount;
  renderWorker.requestRender(request(2));
  ASSERT_TRUE(waitForBarrier(Barrier::Holding));
  EXPECT_TRUE(renderWorker.isBusy());
  EXPECT_EQ(renderWorker.pollResult(), std::nullopt) << "A held render has no result to poll.";
  EXPECT_EQ(wakeCount, wakesBeforeHold) << "A held render has not fired its completion wake.";

  EXPECT_EQ(RenderWorker::releaseCompletionBarrierForTesting(), Barrier::Holding);
  ASSERT_TRUE(WaitUntil([&] { return wakeCount > wakesBeforeHold; }))
      << "The released render must wake its owner.";
  const std::optional<RenderResult> held = PollForResult([&] { return renderWorker.pollResult(); });
  ASSERT_TRUE(held.has_value());
  EXPECT_EQ(held->version, 2u);
  EXPECT_EQ(RenderWorker::completionBarrierForTesting(), Barrier::Off);
}

TEST_F(CompletionBarrierTest, PassesASupersededRenderAndHoldsItsReplacement) {
  RenderWorker renderWorker;
  ASSERT_NO_FATAL_FAILURE(armBarrier());
  renderWorker.requestRender(request(1));
  ASSERT_TRUE(waitForBarrier(Barrier::Holding));

  // Pause the replacement before it renders, so the barrier is seen re-armed in between.
  renderWorker.setReplayDocumentAccessBlockedForTesting(true);
  renderWorker.requestRender(request(2));
  ASSERT_TRUE(waitForBarrier(Barrier::Armed))
      << "A superseded render publishes nothing, so it must pass the barrier unreleased.";
  renderWorker.setReplayDocumentAccessBlockedForTesting(false);
  ASSERT_TRUE(waitForBarrier(Barrier::Holding)) << "The replacement must be held in turn.";
  EXPECT_EQ(renderWorker.pollResult(), std::nullopt);

  EXPECT_EQ(RenderWorker::releaseCompletionBarrierForTesting(), Barrier::Holding);
  const std::optional<RenderResult> result =
      PollForResult([&] { return renderWorker.pollResult(); });
  ASSERT_TRUE(result.has_value());
  EXPECT_EQ(result->version, 2u);
}

TEST_F(CompletionBarrierTest, PassesCancelledAndShutDownRenders) {
  RenderWorker renderWorker;
  ASSERT_NO_FATAL_FAILURE(armBarrier());
  renderWorker.requestRender(request(1));
  ASSERT_TRUE(waitForBarrier(Barrier::Holding));
  renderWorker.cancelInFlight();
  ASSERT_TRUE(WaitForNoRenderInFlight(renderWorker))
      << "A cancelled render must pass the barrier unreleased.";
  EXPECT_EQ(renderWorker.pollResult(), std::nullopt);
  EXPECT_EQ(RenderWorker::completionBarrierForTesting(), Barrier::Armed);

  renderWorker.requestRender(request(2));
  ASSERT_TRUE(waitForBarrier(Barrier::Holding));
  // Shutdown joins the worker, so returning at all shows the held render passed.
  renderWorker.shutdown();
  EXPECT_EQ(RenderWorker::completionBarrierForTesting(), Barrier::Armed);
}

TEST(RenderWorkerTest, DeferredCompositorWarmupParticipatesInDocumentAccessGate) {
  RenderWorker renderWorker({.startMode = RenderWorkerStartMode::Deferred});

  renderWorker.stageCompositorWarmupForTesting(/*pending=*/true, /*active=*/false);
  EXPECT_TRUE(renderWorker.isBusy())
      << "A queued warmup is about to take DocumentWriteAccess, so input must cancel it before "
         "touching the live DOM.";
  renderWorker.cancelInFlight();
  EXPECT_FALSE(renderWorker.isBusy()) << "Cancelling an unclaimed warmup releases the gate now.";

  renderWorker.stageCompositorWarmupForTesting(/*pending=*/false, /*active=*/true);
  EXPECT_TRUE(renderWorker.isBusy());
  renderWorker.cancelInFlight();
  EXPECT_TRUE(renderWorker.isBusy())
      << "An active warmup keeps the gate closed until the worker observes cancellation and "
         "releases DocumentWriteAccess.";
  renderWorker.completeCompositorWarmupForTesting();
  EXPECT_FALSE(renderWorker.isBusy());
}

TEST(RenderWorkerTest, CancellingDeferredCompositorWarmupCannotLoseDocumentWaiterWake) {
  RenderWorker renderWorker({.startMode = RenderWorkerStartMode::Deferred});
  int wakeCount = 0;
  renderWorker.setWakeCallback([&] { ++wakeCount; });

  renderWorker.stageCompositorWarmupForTesting(/*pending=*/true, /*active=*/false);
  renderWorker.cancelInFlight();
  EXPECT_EQ(wakeCount, 1)
      << "Cancelling an unclaimed warmup releases the document gate immediately, so deferred "
         "input needs an immediate retry frame.";

  renderWorker.stageCompositorWarmupForTesting(/*pending=*/false, /*active=*/true);
  renderWorker.cancelInFlight();
  EXPECT_EQ(wakeCount, 1)
      << "An active warmup must keep the document gate closed until its write access is released.";

  // Model cancellation arriving after warmup code's final token check but before its document
  // guard and active-state flag are released. The durable waiter, rather than the sampled token,
  // must cause the retry wake at the actual release edge.
  renderWorker.completeCompositorWarmupForTesting();
  EXPECT_EQ(wakeCount, 2);

  renderWorker.stageCompositorWarmupForTesting(/*pending=*/false, /*active=*/true);
  renderWorker.completeCompositorWarmupForTesting();
  EXPECT_EQ(wakeCount, 2) << "Successful speculative work has no visible state to publish.";
  renderWorker.cancelInFlight();
  EXPECT_EQ(wakeCount, 3)
      << "The cancellation API must also close the check-then-act race where the caller observed "
         "busy immediately before the worker released the gate.";
}

TEST(RenderWorkerTest, BusyWithIdleWakeWakesOnceWhenTheGateOpens) {
  // Everything the worker can reach outlives the renderer, which joins the worker on destruction.
  std::atomic<int> wakeCount = 0;
  svg::SVGDocument document =
      svg::instantiateSubtree(R"svg(<rect width="8" height="8" fill="blue"/>)svg");
  document.setCanvasSize(8, 8);
  svg::Renderer renderer;
  RenderWorker renderWorker({.startMode = RenderWorkerStartMode::Deferred});
  renderWorker.setWakeCallback([&] { ++wakeCount; });

  EXPECT_FALSE(renderWorker.isBusyWithIdleWake());
  renderWorker.stageCompositorWarmupForTesting(/*pending=*/false, /*active=*/true);
  renderWorker.completeCompositorWarmupForTesting();
  EXPECT_EQ(wakeCount, 0) << "An idle check must not register a wake for later warmup.";

  renderWorker.stageCompositorWarmupForTesting(/*pending=*/true, /*active=*/false);
  EXPECT_TRUE(renderWorker.isBusyWithIdleWake());
  EXPECT_EQ(wakeCount, 0) << "The caller waits; it must not be woken while the gate is closed.";
  // The worker claims the queued warmup and later releases the document guard.
  renderWorker.stageCompositorWarmupForTesting(/*pending=*/false, /*active=*/true);
  renderWorker.completeCompositorWarmupForTesting();
  EXPECT_EQ(wakeCount, 1) << "Speculative warmup publishes nothing, so the release must wake.";
  renderWorker.stageCompositorWarmupForTesting(/*pending=*/false, /*active=*/true);
  renderWorker.completeCompositorWarmupForTesting();
  EXPECT_EQ(wakeCount, 1) << "One check registers one wake.";

  // A foreground render supplies its own completion wake. Warmup above is staged through the test
  // hooks; this path runs the real worker.
  renderWorker.setReplayDocumentAccessBlockedForTesting(true);
  renderWorker.requestRender(RenderRequest(renderer, document));
  renderWorker.start();
  EXPECT_TRUE(renderWorker.isBusyWithIdleWake());
  EXPECT_EQ(wakeCount, 1);
  renderWorker.setReplayDocumentAccessBlockedForTesting(false);
  // The worker stages the result, then calls the wake callback after releasing its lock, so the
  // render can leave flight before its wake runs. Wait for the wake itself; the bound only guards
  // against a hang.
  const tests::HangGuard guard;
  ASSERT_TRUE(renderWorker.waitUntilNoRenderInFlightForTesting(guard.deadline()));
  EXPECT_TRUE(WaitUntil([&] { return wakeCount.load() >= 2; }, guard.deadline()))
      << "The foreground render must wake the caller when it completes; wakes=" << wakeCount;
  EXPECT_TRUE(renderWorker.pollResult().has_value());
}

#endif  // DONNER_THREADING_ENABLED

TEST_P(RenderWorkerModeTest, FirstDocumentResultWarmsLayerTilesBeforePublishing) {
  svg::SVGDocument document = svg::instantiateSubtree(R"svg(
    <defs>
      <filter id="f"><feGaussianBlur stdDeviation="2"/></filter>
    </defs>
    <g id="filtered" filter="url(#f)">
      <rect x="1" y="1" width="12" height="12" fill="blue" />
    </g>
  )svg");
  document.setCanvasSize(16, 16);
  svg::Renderer renderer;
  RenderWorker renderWorker(workerOptions());

  RenderRequest request(renderer, document);
  request.version = 1;
  request.documentGeneration = 1;
  renderWorker.requestRender(request);
  const std::optional<RenderResult> result = WaitForRenderResult(renderWorker);
  ASSERT_TRUE(result.has_value());

  const auto stats = renderWorker.compositorRenderFrameStats();
  EXPECT_GT(stats.firstFrameDrawMs, 0.0);
  EXPECT_GT(stats.firstFrameWarmupMs, 0.0)
      << "The first accepted non-Off result must finish its compositor tile warmup";
  EXPECT_FALSE(renderWorker.compositorState().firstFrameWarmupPending);
  EXPECT_FALSE(ContainsFullCanvasTile(*result));
  auto filtered = document.querySelector("#filtered");
  ASSERT_TRUE(filtered.has_value());
  EXPECT_NE(FindLayerTile(*result, filtered->entity()), nullptr);
}

TEST_P(RenderWorkerModeTest, MultiSelectActiveDragMarksEverySelectedLayerAsDragTarget) {
  svg::SVGDocument document = svg::instantiateSubtree(R"svg(
    <rect id="r1" x="10" y="10" width="20" height="20" fill="red" />
    <rect id="r2" x="50" y="10" width="20" height="20" fill="blue" />
  )svg");
  document.setCanvasSize(128, 128);

  const auto r1 = document.querySelector("#r1");
  const auto r2 = document.querySelector("#r2");
  ASSERT_TRUE(r1.has_value());
  ASSERT_TRUE(r2.has_value());
  const Entity r1Entity = r1->entity();
  const Entity r2Entity = r2->entity();

  svg::Renderer renderer;
  RenderWorker renderWorker(workerOptions());

  RenderRequest request(renderer, document);
  request.version = 1;
  request.documentGeneration = 1;
  request.selectedEntity = r1Entity;
  request.dragPreview = RenderRequest::DragPreview{
      .entity = r1Entity,
      .extraEntities = {r2Entity},
      .interactionKind = svg::compositor::InteractionHint::ActiveDrag,
      .translation = Vector2d(16.0, 4.0),
      .pointerDocumentPoint = Vector2d(31.0, 19.0),
      .mouseDown = true,
      .documentFromCachedDocument = Transform2d::Translate(Vector2d(16.0, 4.0)),
      .dragGeneration = 17,
      .contentIdentity = PresentationIdentity{.documentGeneration = 1, .version = 1},
  };
  renderWorker.requestRender(request);

  const std::optional<RenderResult> result = WaitForRenderResult(renderWorker);
  ASSERT_TRUE(result.has_value());
  ASSERT_TRUE(result->compositedPreview.has_value());
  ASSERT_TRUE(result->compositedPreview->representedDragPreview.has_value());
  EXPECT_EQ(result->compositedPreview->representedDragPreview->extraEntities,
            std::vector<Entity>{r2Entity});
  EXPECT_EQ(result->compositedPreview->representedDragPreview->pointerDocumentPoint,
            Vector2d(31.0, 19.0));
  EXPECT_TRUE(result->compositedPreview->representedDragPreview->mouseDown);
  EXPECT_TRUE(result->compositedPreview->representedDragPreview->contentIdentity.sameContent(
      PresentationIdentity{.documentGeneration = 1, .version = 1}));

  const auto dragTileFor = [&](Entity entity) {
    return std::ranges::find_if(result->compositedPreview->tiles,
                                [entity](const RenderResult::CompositedTile& tile) {
                                  return tile.isDragTarget && tile.layerEntity == entity;
                                });
  };
  EXPECT_NE(dragTileFor(r1Entity), result->compositedPreview->tiles.end());
  EXPECT_NE(dragTileFor(r2Entity), result->compositedPreview->tiles.end());
}

TEST_P(RenderWorkerModeTest, SelectedZoomOnlyComposesRequestedSnapshots) {
  svg::SVGDocument document = svg::instantiateSubtree(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 64 64">
      <rect width="64" height="64" fill="white"/>
      <rect id="selected" x="20" y="20" width="24" height="24" fill="red"/>
    </svg>
  )svg");
  auto selected = document.querySelector("#selected");
  ASSERT_THAT(selected, testing::Optional(testing::_));
  const Entity entity = selected->entity();

  ViewportState viewport;
  viewport.paneSize = Vector2d(64.0, 64.0);
  viewport.documentViewBox = Box2d::FromXYWH(0.0, 0.0, 64.0, 64.0);
  viewport.devicePixelRatio = 1.0;
  viewport.zoom = 1.0;
  viewport.panDocPoint = Vector2d(32.0, 32.0);
  viewport.panScreenPoint = Vector2d(32.0, 32.0);

  svg::Renderer renderer;
  RenderWorker renderWorker(workerOptions());
  std::uint64_t version = 0;
  const auto renderAtZoom = [&](double zoom, bool capture) {
    viewport.zoomAround(zoom, viewport.paneCenter());
    const EditorRasterViewport rasterViewport = viewport.rasterViewport();
    document.setCanvasSize(rasterViewport.semanticCanvasSizePx.x,
                           rasterViewport.semanticCanvasSizePx.y);
    RenderRequest request(renderer, document);
    request.version = ++version;
    request.documentGeneration = 1;
    request.rasterViewport = rasterViewport;
    request.selectedEntity = entity;
    request.dragPreview = RenderRequest::DragPreview{
        .entity = entity,
        .interactionKind = svg::compositor::InteractionHint::Selection,
    };
    request.captureCpuSnapshot = capture;
    renderWorker.requestRender(request);
    return WaitForRenderResult(renderWorker);
  };
  ASSERT_THAT(renderAtZoom(1.0, false), testing::Optional(testing::_));

  const auto tiled = renderAtZoom(1.5, false);
  ASSERT_THAT(tiled, testing::Optional(testing::_));
  ASSERT_THAT(tiled->compositedPreview, testing::Optional(testing::_));
  EXPECT_THAT(tiled->compositedPreview->tiles, testing::Not(testing::IsEmpty()));
  EXPECT_THAT(FindLayerTile(*tiled, entity), testing::NotNull());
  EXPECT_THAT(tiled->bitmap.pixels, testing::IsEmpty());
  EXPECT_EQ(renderWorker.compositorRenderFrameStats().mainComposeCount, 0)
      << "tile presentation must not also compose an unused main frame after zoom";

  const auto captured = renderAtZoom(2.0, true);
  ASSERT_THAT(captured, testing::Optional(testing::_));
  EXPECT_EQ(renderWorker.compositorRenderFrameStats().mainComposeCount, 1);
  ASSERT_THAT(captured->bitmap.pixels, testing::Not(testing::IsEmpty()));

  svg::Renderer referenceRenderer;
  RenderWorker referenceRenderWorker;
  referenceRenderWorker.setCompositedRenderingMode(CompositedRenderingMode::Off);
  RenderRequest referenceRequest(referenceRenderer, document);
  referenceRequest.version = 1;
  referenceRequest.documentGeneration = 1;
  referenceRequest.rasterViewport = viewport.rasterViewport();
  referenceRequest.captureCpuSnapshot = true;
  referenceRenderWorker.requestRender(referenceRequest);
  const auto reference = WaitForRenderResult(referenceRenderWorker);
  ASSERT_THAT(reference, testing::Optional(testing::_));
  tests::CompareBitmapToBitmap(captured->bitmap, reference->bitmap, "selected_zoom_capture",
                               tests::PixelmatchIdentityParams());

  const auto tiledAgain = renderAtZoom(2.5, false);
  ASSERT_THAT(tiledAgain, testing::Optional(testing::_));
  ASSERT_THAT(tiledAgain->compositedPreview, testing::Optional(testing::_));
  EXPECT_THAT(tiledAgain->compositedPreview->tiles, testing::Not(testing::IsEmpty()));
  EXPECT_EQ(renderWorker.compositorRenderFrameStats().mainComposeCount, 0)
      << "a prior snapshot request must not make tile-only frames compose again";
}

TEST_P(RenderWorkerModeTest, NestedMultiSelectionNeverPublishesOverlappingLayers) {
  constexpr std::string_view kNestedSelectionSvg = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 64 64">
      <rect x="0" y="0" width="64" height="64" fill="white"/>
      <g id="parent">
        <rect id="child" x="12" y="12" width="24" height="24" fill="red"/>
      </g>
    </svg>
  )svg";
  svg::SVGDocument document = svg::instantiateSubtree(std::string(kNestedSelectionSvg));
  document.setCanvasSize(64, 64);
  auto parent = document.querySelector("#parent");
  auto child = document.querySelector("#child");
  ASSERT_TRUE(parent.has_value());
  ASSERT_TRUE(child.has_value());
  const Entity parentEntity = parent->entity();
  const Entity childEntity = child->entity();

  svg::Renderer renderer;
  RenderWorker renderWorker(workerOptions());
  RenderRequest request(renderer, document);
  request.version = 1;
  request.documentGeneration = 1;
  request.captureCpuSnapshot = true;
  request.selectedEntity = parentEntity;
  request.dragPreview = RenderRequest::DragPreview{
      .entity = parentEntity,
      .extraEntities = {childEntity},
      .interactionKind = svg::compositor::InteractionHint::ActiveDrag,
  };
  renderWorker.requestRender(request);
  const std::optional<RenderResult> layered = WaitForRenderResult(renderWorker);

  ASSERT_TRUE(layered.has_value());
  ASSERT_TRUE(layered->compositedPreview.has_value());
  EXPECT_FALSE(ContainsFullCanvasTile(*layered));
  EXPECT_NE(FindLayerTile(*layered, parentEntity), nullptr);
  EXPECT_EQ(FindLayerTile(*layered, childEntity), nullptr)
      << "A nested child selection must stay inside its already-promoted parent tile";
  EXPECT_EQ(layered->compositedPreview->entity, parentEntity);

  svg::SVGDocument reversedDocument = svg::instantiateSubtree(std::string(kNestedSelectionSvg));
  reversedDocument.setCanvasSize(64, 64);
  auto reversedParent = reversedDocument.querySelector("#parent");
  auto reversedChild = reversedDocument.querySelector("#child");
  ASSERT_TRUE(reversedParent.has_value());
  ASSERT_TRUE(reversedChild.has_value());
  const Entity reversedParentEntity = reversedParent->entity();
  const Entity reversedChildEntity = reversedChild->entity();
  svg::Renderer reversedRenderer;
  RenderWorker reversedRenderWorker;
  RenderRequest reversedRequest(reversedRenderer, reversedDocument);
  reversedRequest.version = 1;
  reversedRequest.documentGeneration = 1;
  reversedRequest.captureCpuSnapshot = true;
  reversedRequest.selectedEntity = reversedChildEntity;
  reversedRequest.dragPreview = RenderRequest::DragPreview{
      .entity = reversedChildEntity,
      .extraEntities = {reversedParentEntity},
      .interactionKind = svg::compositor::InteractionHint::ActiveDrag,
  };
  reversedRenderWorker.requestRender(reversedRequest);
  const std::optional<RenderResult> reversed = WaitForRenderResult(reversedRenderWorker);
  ASSERT_TRUE(reversed.has_value());
  ASSERT_TRUE(reversed->compositedPreview.has_value());
  EXPECT_NE(FindLayerTile(*reversed, reversedChildEntity), nullptr);
  EXPECT_EQ(FindLayerTile(*reversed, reversedParentEntity), nullptr);
  EXPECT_TRUE(reversed->compositedPreview->entity == entt::null)
      << "A partially promoted nested selection must require rendered drag frames";

  svg::SVGDocument referenceDocument = svg::instantiateSubtree(std::string(kNestedSelectionSvg));
  referenceDocument.setCanvasSize(64, 64);
  svg::Renderer referenceRenderer;
  RenderWorker directRenderer;
  directRenderer.setCompositedRenderingMode(CompositedRenderingMode::Off);
  RenderRequest referenceRequest(referenceRenderer, referenceDocument);
  referenceRequest.version = 1;
  referenceRequest.documentGeneration = 1;
  referenceRequest.captureCpuSnapshot = true;
  directRenderer.requestRender(referenceRequest);
  const std::optional<RenderResult> reference = WaitForRenderResult(directRenderer);
  ASSERT_TRUE(reference.has_value());

  const svg::RendererBitmap layeredPixels = FullCanvasPixels(*layered);
  const svg::RendererBitmap reversedPixels = FullCanvasPixels(*reversed);
  const svg::RendererBitmap referencePixels = FullCanvasPixels(*reference);
  ASSERT_EQ(layeredPixels.dimensions, referencePixels.dimensions);
  EXPECT_EQ(layeredPixels.pixels, referencePixels.pixels)
      << "Nested multi-selection must not double-render the child's pixels";
  ASSERT_EQ(reversedPixels.dimensions, referencePixels.dimensions);
  EXPECT_EQ(reversedPixels.pixels, referencePixels.pixels)
      << "Reversing nested selection order must not change pixels";
}

/// Published name of a promotion outcome's result, so a mismatch prints a readable reason.
std::string PromotionResultName(const InteractionPromotionOutcome& outcome) {
  return InteractionPromotionResultName(outcome);
}

/// Renders \p svgSource once per entry of \p selectPerRender, selecting \p selector for an active
/// drag in the renders whose entry is true, and returns every result.
std::vector<RenderResult> RenderSelectionSequence(std::string_view svgSource, const char* selector,
                                                  std::span<const bool> selectPerRender,
                                                  Entity* selectedEntity) {
  svg::SVGDocument document = svg::instantiateSubtree(std::string(svgSource));
  document.setCanvasSize(64, 64);
  auto selected = document.querySelector(selector);
  if (!selected.has_value()) {
    ADD_FAILURE() << "missing " << selector;
    return {};
  }
  *selectedEntity = selected->entity();

  svg::Renderer renderer;
  RenderWorker renderWorker;
  std::vector<RenderResult> results;
  for (std::size_t index = 0; index < selectPerRender.size(); ++index) {
    RenderRequest request(renderer, document);
    request.version = index + 1;
    request.documentGeneration = 1;
    if (selectPerRender[index]) {
      request.selectedEntity = *selectedEntity;
      request.dragPreview = RenderRequest::DragPreview{
          .entity = *selectedEntity,
          .interactionKind = svg::compositor::InteractionHint::ActiveDrag,
      };
    }
    renderWorker.requestRender(request);
    std::optional<RenderResult> result = WaitForRenderResult(renderWorker);
    if (!result.has_value()) {
      ADD_FAILURE() << "render " << index + 1 << " produced no result";
      return {};
    }
    results.push_back(std::move(*result));
  }
  return results;
}

TEST(RenderWorkerTest, PublishesAdmittedInteractionPromotionWithItsBudgetInputs) {
  // The first render has no selection, so its retained tiles exist when the second render
  // requests the promotion and the sampled retained total is nonzero.
  constexpr std::array<bool, 2> kSelectPerRender = {false, true};
  Entity entity = entt::null;
  const std::vector<RenderResult> results = RenderSelectionSequence(
      R"svg(
        <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 64 64">
          <rect x="0" y="0" width="64" height="64" fill="white"/>
          <rect id="target" x="12" y="12" width="24" height="24" fill="red"/>
        </svg>
      )svg",
      "#target", kSelectPerRender, &entity);
  ASSERT_EQ(results.size(), 2u);
  EXPECT_THAT(results[0].interactionPromotion,
              AllOf(Field("requested", &InteractionPromotionOutcome::requested, false),
                    ResultOf("result name", PromotionResultName, "None")));

  const RenderResult& result = results[1];
  ASSERT_TRUE(result.compositedPreview.has_value());
  EXPECT_EQ(result.compositedPreview->entity, entity);
  const std::size_t budget = svg::compositor::EffectiveCompositorMemoryBudget();
  EXPECT_THAT(
      result.interactionPromotion,
      AllOf(Field("requested", &InteractionPromotionOutcome::requested, true),
            Field("entity", &InteractionPromotionOutcome::entity, entity),
            ResultOf("result name", PromotionResultName, "PromotedLayer"),
            Field("retainedBitmapBytes", &InteractionPromotionOutcome::retainedBitmapBytes,
                  AllOf(Gt(0u), ::testing::Lt(budget))),
            Field("memoryBudgetBytes", &InteractionPromotionOutcome::memoryBudgetBytes, budget)));
}

TEST(RenderWorkerTest, PublishesRefusedInteractionPromotionReason) {
  // The selected rectangle's complete interaction tile is far larger than the largest tile the
  // compositor admits. The first request is admitted before the compositor has a viewport, and its
  // first frame drops the oversized tile. Every later request, the retry in that render and the
  // request in the next, is refused with MemoryLimit by the cached refusal of that interaction
  // root, not by the total budget: the retained total stays far below it.
  constexpr std::array<bool, 2> kSelectPerRender = {true, true};
  Entity entity = entt::null;
  const std::vector<RenderResult> results = RenderSelectionSequence(
      R"svg(
        <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 64 64">
          <rect x="0" y="0" width="64" height="64" fill="white"/>
          <rect id="target" x="-6000" y="-6000" width="12064" height="12064" fill="red"/>
        </svg>
      )svg",
      "#target", kSelectPerRender, &entity);
  ASSERT_EQ(results.size(), 2u);
  const RenderResult& result = results[1];
  ASSERT_TRUE(result.compositedPreview.has_value());
  EXPECT_THAT(result.compositedPreview->entity, ::testing::Eq(Entity{entt::null}))
      << "A refused promotion must leave the drag without a drag-target layer";

  const std::size_t budget = svg::compositor::EffectiveCompositorMemoryBudget();
  EXPECT_THAT(
      result.interactionPromotion,
      AllOf(Field("requested", &InteractionPromotionOutcome::requested, true),
            Field("entity", &InteractionPromotionOutcome::entity, entity),
            ResultOf("result name", PromotionResultName, "MemoryLimit"),
            Field("retainedBitmapBytes", &InteractionPromotionOutcome::retainedBitmapBytes,
                  ::testing::Lt(budget)),
            Field("memoryBudgetBytes", &InteractionPromotionOutcome::memoryBudgetBytes, budget)));
}

TEST_P(RenderWorkerModeTest, PendingParentDemotionDoesNotClaimMovableChildCoverage) {
  svg::SVGDocument document = svg::instantiateSubtree(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 64 64">
      <g id="parent">
        <rect id="child" x="12" y="12" width="24" height="24" fill="red"/>
      </g>
    </svg>
  )svg");
  document.setCanvasSize(64, 64);
  auto parent = document.querySelector("#parent");
  auto child = document.querySelector("#child");
  ASSERT_TRUE(parent.has_value());
  ASSERT_TRUE(child.has_value());
  const Entity parentEntity = parent->entity();
  const Entity childEntity = child->entity();

  svg::Renderer renderer;
  RenderWorker renderWorker(workerOptions());
  const auto renderSelected = [&](std::uint64_t version, Entity selectedEntity) {
    RenderRequest request(renderer, document);
    request.version = version;
    request.documentGeneration = 1;
    request.selectedEntity = selectedEntity;
    request.dragPreview = RenderRequest::DragPreview{
        .entity = selectedEntity,
        .interactionKind = svg::compositor::InteractionHint::ActiveDrag,
    };
    renderWorker.requestRender(request);
    return WaitForRenderResult(renderWorker);
  };

  const std::optional<RenderResult> parentResult = renderSelected(1, parentEntity);
  ASSERT_TRUE(parentResult.has_value());
  ASSERT_TRUE(parentResult->compositedPreview.has_value());
  EXPECT_EQ(parentResult->compositedPreview->entity, parentEntity);

  const std::optional<RenderResult> childResult = renderSelected(2, childEntity);
  ASSERT_TRUE(childResult.has_value());
  ASSERT_TRUE(childResult->compositedPreview.has_value());
  EXPECT_NE(FindLayerTile(*childResult, parentEntity), nullptr)
      << "The previous parent layer may remain cached during demotion hysteresis";
  EXPECT_EQ(FindLayerTile(*childResult, childEntity), nullptr);
  EXPECT_TRUE(childResult->compositedPreview->entity == entt::null)
      << "A pending previous-selection parent is not a movable layer for the child request";
}

TEST(RenderWorkerE2ETest, UnbundledDonnerDDragMarksEveryComponentAsDragTarget) {
  const donner::tests::RequiredRunfile splashFile =
      donner::tests::ReadRequiredRunfile("donner_splash.svg");
  DONNER_REQUIRE_RUNFILE(splashFile);

  EditorApp app;
  ASSERT_TRUE(app.loadFromString(splashFile.contents));
  auto donnerD = app.document().document().querySelector("#Donner_D");
  ASSERT_TRUE(donnerD.has_value());
  ASSERT_TRUE(app.unbundleCompoundPath(*donnerD));
  ASSERT_TRUE(app.flushFrame());
  ASSERT_EQ(app.selectedElements().size(), 2u);

  const std::vector<svg::SVGElement> unbundled = app.selectedElements();
  const Entity firstEntity = unbundled[0].entity();
  const Entity secondEntity = unbundled[1].entity();

  SelectTool selectTool;
  selectTool.onMouseDown(app, Vector2d(320.0, 400.0), MouseModifiers{});
  selectTool.onMouseMove(app, Vector2d(336.0, 404.0), /*buttonHeld=*/true);
  ASSERT_TRUE(app.flushFrame());
  const std::optional<SelectTool::ActiveDragPreview> activeDrag = selectTool.activeDragPreview();
  ASSERT_TRUE(activeDrag.has_value());
  EXPECT_EQ(activeDrag->entity, firstEntity);
  EXPECT_EQ(activeDrag->extraEntities, std::vector<Entity>{secondEntity});

  svg::Renderer renderer;
  RenderWorker renderWorker;

  RenderRequest request(renderer, app.document().document());
  request.version = 1;
  request.documentGeneration = app.document().documentGeneration();
  request.selectedEntity = firstEntity;
  request.dragPreview = RenderRequest::DragPreview{
      .entity = activeDrag->entity,
      .extraEntities = activeDrag->extraEntities,
      .interactionKind = svg::compositor::InteractionHint::ActiveDrag,
      .translation = activeDrag->translation,
      .documentFromCachedDocument = activeDrag->documentFromCachedDocument,
      .dragGeneration = activeDrag->dragGeneration,
  };
  renderWorker.requestRender(request);

  const std::optional<RenderResult> result = WaitForRenderResult(renderWorker);
  ASSERT_TRUE(result.has_value());
  ASSERT_TRUE(result->compositedPreview.has_value());
  ASSERT_TRUE(result->compositedPreview->representedDragPreview.has_value());
  EXPECT_EQ(result->compositedPreview->representedDragPreview->extraEntities,
            std::vector<Entity>{secondEntity});

  const auto dragTileFor = [&](Entity entity) {
    return std::ranges::find_if(result->compositedPreview->tiles,
                                [entity](const RenderResult::CompositedTile& tile) {
                                  return tile.isDragTarget && tile.layerEntity == entity;
                                });
  };
  EXPECT_NE(dragTileFor(firstEntity), result->compositedPreview->tiles.end());
  EXPECT_NE(dragTileFor(secondEntity), result->compositedPreview->tiles.end());
}

TEST_P(RenderWorkerModeTest, OffModeFullCanvasCarriesBoundedRasterViewportGeometry) {
  svg::SVGDocument document = svg::instantiateSubtree(R"svg(
    <rect x="150" y="250" width="20" height="20" fill="red" />
  )svg");
  document.svgElement().setViewBox(100.0, 200.0, 1000.0, 1000.0);
  document.setCanvasSize(8192, 8192);

  svg::Renderer renderer;
  RenderWorker renderWorker(workerOptions());
  renderWorker.setCompositedRenderingMode(CompositedRenderingMode::Off);

  RenderRequest request(renderer, document);
  request.version = 1;
  request.rasterViewport = EditorRasterViewport{
      .documentRect = Box2d::FromXYWH(150.0, 250.0, 100.0, 80.0),
      .outputSizePx = Vector2i(400, 320),
      .semanticCanvasSizePx = Vector2i(8192, 8192),
      .outputFromDocument =
          Transform2d::Translate(Vector2d(-150.0, -250.0)) * Transform2d::Scale(4.0),
      .viewportBounded = true,
  };
  renderWorker.requestRender(request);

  const std::optional<RenderResult> result = WaitForRenderResult(renderWorker);
  ASSERT_TRUE(result.has_value());
  ASSERT_TRUE(result->compositedPreview.has_value());
  ASSERT_EQ(result->compositedPreview->tiles.size(), 1u);
  const RenderResult::CompositedTile& tile = result->compositedPreview->tiles.front();
  EXPECT_EQ(tile.id, "full-canvas");
  EXPECT_EQ(tile.rasterCanvasSize, Vector2i(400, 320));
  EXPECT_EQ(tile.canvasOffsetDoc, Vector2d(50.0, 50.0));
  EXPECT_EQ(tile.bitmapDimsDoc, Vector2d(100.0, 80.0));
}

TEST_P(RenderWorkerModeTest, FreshOffModeFullCanvasFramesHaveDistinctTextureIdentity) {
  svg::SVGDocument document = svg::instantiateSubtree(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="200" height="100" viewBox="0 0 200 100">
      <rect x="0" y="0" width="100" height="100" fill="red"/>
      <rect x="100" y="0" width="100" height="100" fill="blue"/>
    </svg>
  )svg");
  document.setCanvasSize(200, 100);

  svg::Renderer renderer;
  RenderWorker renderWorker(workerOptions());
  renderWorker.setCompositedRenderingMode(CompositedRenderingMode::Off);
  RenderRequest request(renderer, document);
  request.version = 7;
  request.documentGeneration = 1;
  request.rasterViewport = EditorRasterViewport{
      .documentRect = Box2d::FromXYWH(0.0, 0.0, 100.0, 100.0),
      .outputSizePx = Vector2i(64, 64),
      .semanticCanvasSizePx = Vector2i(200, 100),
      .outputFromDocument = Transform2d::Scale(0.64),
      .viewportBounded = true,
  };
  renderWorker.requestRender(request);
  const std::optional<RenderResult> first = WaitForRenderResult(renderWorker);

  request.rasterViewport.documentRect = Box2d::FromXYWH(100.0, 0.0, 100.0, 100.0);
  request.rasterViewport.outputFromDocument =
      Transform2d::Translate(Vector2d(-100.0, 0.0)) * Transform2d::Scale(0.64);
  renderWorker.requestRender(request);
  const std::optional<RenderResult> second = WaitForRenderResult(renderWorker);

  ASSERT_TRUE(first.has_value());
  ASSERT_TRUE(second.has_value());
  ASSERT_TRUE(first->compositedPreview.has_value());
  ASSERT_TRUE(second->compositedPreview.has_value());
  ASSERT_EQ(first->compositedPreview->tiles.size(), 1u);
  ASSERT_EQ(second->compositedPreview->tiles.size(), 1u);
  const RenderResult::CompositedTile& firstTile = first->compositedPreview->tiles.front();
  const RenderResult::CompositedTile& secondTile = second->compositedPreview->tiles.front();
  ASSERT_EQ(firstTile.id, "full-canvas");
  ASSERT_EQ(secondTile.id, "full-canvas");
  ASSERT_EQ(firstTile.rasterCanvasSize, secondTile.rasterCanvasSize);
  EXPECT_NE(TextureIdentityForCompositedTile(firstTile),
            TextureIdentityForCompositedTile(secondTile))
      << "A fresh viewport-bounded payload must replace the cached full-canvas texture even when "
         "the document version and output dimensions are unchanged.";

  const auto centerPixel = [](const svg::RendererBitmap& bitmap) {
    const int x = bitmap.dimensions.x / 2;
    const int y = bitmap.dimensions.y / 2;
    const std::size_t offset =
        static_cast<std::size_t>(y) * bitmap.rowBytes + static_cast<std::size_t>(x) * 4u;
    return std::array<uint8_t, 4>{bitmap.pixels[offset], bitmap.pixels[offset + 1u],
                                  bitmap.pixels[offset + 2u], bitmap.pixels[offset + 3u]};
  };
  const svg::RendererBitmap firstBitmap = MaterializeTileBitmap(firstTile);
  const svg::RendererBitmap secondBitmap = MaterializeTileBitmap(secondTile);
  ASSERT_FALSE(firstBitmap.empty());
  ASSERT_FALSE(secondBitmap.empty());
  EXPECT_THAT(centerPixel(firstBitmap),
              Rgba(Gt(200), ::testing::Lt(80), ::testing::Lt(80), Gt(200)));
  EXPECT_THAT(centerPixel(secondBitmap),
              Rgba(::testing::Lt(80), ::testing::Lt(80), Gt(200), Gt(200)));
}

TEST_P(RenderWorkerModeTest, SimpleIdleSelectionPublishesThreeImmediateLayers) {
  svg::SVGDocument document = svg::instantiateSubtree(R"svg(
    <rect id="under" x="2" y="2" width="8" height="8" fill="blue" />
    <rect id="target" x="24" y="2" width="8" height="8" fill="red" />
    <rect id="over" x="46" y="2" width="8" height="8" fill="green" />
  )svg");
  document.setCanvasSize(64, 64);

  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());
  const Entity targetEntity = target->entity();

  svg::Renderer renderer;
  RenderWorker renderWorker(workerOptions());

  const auto waitForResult = [&]() -> std::optional<RenderResult> {
    // 30s budget - generous for a loaded self-hosted CI runner (see
    // WaitForRenderResult).
    return WaitForRenderResult(renderWorker);
  };
  const auto postSelection = [&](std::uint64_t version) {
    RenderRequest request(renderer, document);
    request.version = version;
    request.documentGeneration = 1;
    request.selectedEntity = targetEntity;
    renderWorker.requestRender(request);
    return waitForResult();
  };

  const auto expectThreeImmediateLayers = [&](const std::optional<RenderResult>& result) {
    ASSERT_TRUE(result.has_value());
    ASSERT_TRUE(result->compositedPreview.has_value());
    EXPECT_FALSE(ContainsFullCanvasTile(*result));
    ASSERT_EQ(result->compositedPreview->tiles.size(), 3u);
    EXPECT_EQ(result->compositedPreview->tiles[0].kind,
              RenderResult::CompositedTile::Kind::Immediate);
    EXPECT_EQ(result->compositedPreview->tiles[1].kind, RenderResult::CompositedTile::Kind::Layer);
    EXPECT_EQ(result->compositedPreview->tiles[1].layerEntity, targetEntity);
    EXPECT_EQ(result->compositedPreview->tiles[2].kind,
              RenderResult::CompositedTile::Kind::Immediate);

    const auto compositeTiles = renderWorker.compositorCompositeTiles();
    ASSERT_EQ(compositeTiles.size(), 3u) << DescribeCompositeSegments(compositeTiles);
    EXPECT_TRUE(
        std::ranges::all_of(compositeTiles, [](const auto& tile) { return tile.immediate; }))
        << "A simple selected scene should keep bg/selection/fg as explicit paint-order layers "
           "while rendering each one immediately.\n"
        << DescribeCompositeSegments(compositeTiles);
  };

  expectThreeImmediateLayers(postSelection(1));
  renderWorker.setCompositedRenderingMode(CompositedRenderingMode::FilterOnly);
  expectThreeImmediateLayers(postSelection(2));
}

TEST(RenderWorkerE2ETest, SplashDonnerSelectionExposesEligibleStaticSpansForLayerPanel) {
  const donner::tests::RequiredRunfile splashFile =
      donner::tests::ReadRequiredRunfile("donner_splash.svg");
  DONNER_REQUIRE_RUNFILE(splashFile);

  EditorApp app;
  ASSERT_TRUE(app.loadFromString(splashFile.contents));
  const EditorRasterViewport rasterViewport = SplashDonnerHighZoomRasterViewport();
  ASSERT_THAT(rasterViewport.viewportBounded, ::testing::IsTrue());
  app.document().document().setCanvasSize(rasterViewport.semanticCanvasSizePx.x,
                                          rasterViewport.semanticCanvasSizePx.y);
  auto target = app.document().document().querySelector("#Donner_D");
  ASSERT_TRUE(target.has_value());
  const Entity targetEntity = target->entity();

  svg::Renderer renderer;
  RenderWorker renderWorker;

  RenderRequest request(renderer, app.document().document());
  request.version = 1;
  request.documentGeneration = 1;
  request.rasterViewport = rasterViewport;
  request.selectedEntity = targetEntity;
  request.dragPreview = RenderRequest::DragPreview{
      .entity = targetEntity,
      .interactionKind = svg::compositor::InteractionHint::Selection,
  };
  renderWorker.requestRender(request);

  const std::optional<RenderResult> result = WaitForRenderResult(renderWorker);
  ASSERT_THAT(result, ::testing::Optional(::testing::_))
      << "No layer preview at output size " << rasterViewport.outputSizePx;
  ASSERT_TRUE(result->compositedPreview.has_value());

  const auto compositeTiles = renderWorker.compositorCompositeTiles();
  const auto isSegment = [](const auto& tile) {
    return tile.kind == svg::compositor::CompositorController::CompositeTileSnapshot::Kind::Segment;
  };
  const int segmentCount =
      static_cast<int>(std::count_if(compositeTiles.begin(), compositeTiles.end(), isSegment));
  const int immediateEligibleSegmentCount = static_cast<int>(
      std::count_if(compositeTiles.begin(), compositeTiles.end(), [&](const auto& tile) {
        return isSegment(tile) && tile.visible && !tile.hasExpensiveEffect &&
               tile.estimatedDrawOps > 0;
      }));

  EXPECT_GT(segmentCount, 0);
  // The deterministic immediate heuristic exposes the eligible (visible, cheap,
  // non-expensive) static spans for the layer panel. We intentionally do NOT
  // assert on how many of them the planner actually promotes to `immediate` this
  // frame: that count depends on the gradient cost estimate vs the per-frame
  // budget, which at this test's high zoom legitimately caches large gradient
  // spans, and since the #633 paint-leak fix the immediate-vs-cached choice is a
  // pure performance decision (identical pixels either way). Asserting a positive
  // promotion count here made the test runner/zoom-sensitive (it failed under
  // load and at high zoom); eligibility is the CPU-invariant property worth
  // gating.
  EXPECT_GT(immediateEligibleSegmentCount, 0)
      << "The real splash should expose at least one cheap visible static span when a Donner "
         "letter is selected.\n"
      << DescribeCompositeSegments(compositeTiles);
}

TEST(RenderWorkerE2ETest, SplashDonnerNDragPublishesImmediateLayerForLayerPanel) {
  const donner::tests::RequiredRunfile splashFile =
      donner::tests::ReadRequiredRunfile("donner_splash.svg");
  DONNER_REQUIRE_RUNFILE(splashFile);

  EditorApp app;
  ASSERT_TRUE(app.loadFromString(splashFile.contents));
  const EditorRasterViewport rasterViewport =
      SplashDonnerHighZoomRasterViewport(Vector2d(435.0, 350.0));
  ASSERT_THAT(rasterViewport.viewportBounded, ::testing::IsTrue());
  app.document().document().setCanvasSize(rasterViewport.semanticCanvasSizePx.x,
                                          rasterViewport.semanticCanvasSizePx.y);
  auto target = app.document().document().querySelector("#Donner_N_1");
  ASSERT_TRUE(target.has_value());
  const Entity targetEntity = target->entity();

  svg::Renderer renderer;
  RenderWorker renderWorker;

  RenderRequest request(renderer, app.document().document());
  request.version = 1;
  request.documentGeneration = 1;
  request.rasterViewport = rasterViewport;
  request.selectedEntity = targetEntity;
  request.dragPreview = RenderRequest::DragPreview{
      .entity = targetEntity,
      .interactionKind = svg::compositor::InteractionHint::ActiveDrag,
  };
  renderWorker.requestRender(request);

  const std::optional<RenderResult> result = WaitForRenderResult(renderWorker);
  ASSERT_THAT(result, ::testing::Optional(::testing::_))
      << "No layer preview at output size " << rasterViewport.outputSizePx;
  ASSERT_TRUE(result->compositedPreview.has_value());
  const auto resources = renderer.resourceStats();
  EXPECT_FALSE(resources.filterBudgetRejected);
  EXPECT_FALSE(resources.surfaceBudgetRejected);

  const auto compositeTiles = renderWorker.compositorCompositeTiles();
  const std::string targetTileId = "layer:" + std::to_string(static_cast<unsigned>(targetEntity));
  const auto dragTile =
      std::find_if(compositeTiles.begin(), compositeTiles.end(), [&](const auto& tile) {
        return tile.kind ==
                   svg::compositor::CompositorController::CompositeTileSnapshot::Kind::Layer &&
               tile.id == targetTileId && tile.isDragTarget;
      });
  ASSERT_NE(dragTile, compositeTiles.end()) << DescribeCompositeSegments(compositeTiles);
  EXPECT_GT(dragTile->estimatedDrawOps, 0);
  EXPECT_GT(dragTile->immediateBudgetMs, 0.0);
  EXPECT_TRUE(dragTile->immediate)
      << "A cheap actively-dragged Donner N should stay promoted for paint-order splitting but "
         "render as a direct/immediate layer instead of a retained cached texture.\n"
      << DescribeCompositeSegments(compositeTiles);
}

#if DONNER_THREADING_ENABLED
TEST(RenderWorkerTest, IdleMaintenanceWakeRunsOnWorkerWithoutAFrame) {
  std::atomic<int> polls{0};
  RenderWorker renderer;
  renderer.setIdleMaintenance([&] { polls.fetch_add(1, std::memory_order_release); },
                              [] { return false; });
  const tests::HangGuard guard;
  ASSERT_TRUE(
      WaitUntil([&] { return polls.load(std::memory_order_acquire) > 0; }, guard.deadline()));
  const int beforeWake = polls.load(std::memory_order_acquire);

  renderer.requestIdleMaintenance();
  EXPECT_TRUE(WaitUntil([&] { return polls.load(std::memory_order_acquire) > beforeWake; },
                        guard.deadline()))
      << "an idle worker must drain a cross-thread retirement without another render request";
  renderer.shutdown();
}

TEST(RenderWorkerTest, IdleWarmupRunsAfterTheFirstRenderUntilItIsDone) {
  svg::SVGDocument document =
      svg::instantiateSubtree(R"svg(<rect width="16" height="16" fill="blue"/>)svg");
  document.setCanvasSize(16, 16);
  svg::Renderer renderer;
  std::atomic<int> idleCycles{0};
  std::atomic<int> steps{0};
  RenderWorker worker;
  worker.setIdleMaintenance([&] { idleCycles.fetch_add(1, std::memory_order_acq_rel); },
                            [] { return false; });
  worker.setIdleWarmup([&] { return steps.fetch_add(1, std::memory_order_acq_rel) + 1 < 3; });
  const auto waitForIdleCycles = [&](int count) {
    const int before = idleCycles.load(std::memory_order_acquire);
    const tests::HangGuard guard;
    return WaitUntil(
        [&] {
          worker.requestIdleMaintenance();
          return idleCycles.load(std::memory_order_acquire) >= before + count;
        },
        guard.deadline());
  };
  ASSERT_TRUE(waitForIdleCycles(3));
  EXPECT_EQ(steps.load(std::memory_order_acquire), 0) << "nothing was rendered yet";

  RenderRequest request(renderer, document);
  request.version = 1;
  worker.requestRender(request);
  ASSERT_TRUE(PollForResult([&] { return worker.pollResult(); }).has_value());
  const tests::HangGuard guard;
  ASSERT_TRUE(
      WaitUntil([&] { return steps.load(std::memory_order_acquire) >= 3; }, guard.deadline()));
  ASSERT_TRUE(waitForIdleCycles(3));
  EXPECT_EQ(steps.load(std::memory_order_acquire), 3) << "a finished warmup must not run again";
}

TEST(RenderWorkerTest, RenderRequestedDuringIdleWarmupRunsBeforeTheNextStep) {
  svg::SVGDocument document =
      svg::instantiateSubtree(R"svg(<rect width="16" height="16" fill="blue"/>)svg");
  document.setCanvasSize(16, 16);
  svg::Renderer renderer;
  std::atomic<int> rendersDone{0};
  std::promise<void> firstStepStarted;
  std::promise<void> requested;
  std::promise<int> rendersBeforeSecondStep;
  int steps = 0;  // Worker thread only.
  RenderWorker worker;
  // The deferred compositor warmup would be other work between the two steps.
  worker.setCompositedRenderingMode(CompositedRenderingMode::Off);
  worker.setWakeCallback([&] { rendersDone.fetch_add(1, std::memory_order_acq_rel); });
  worker.setIdleWarmup([&] {
    if (++steps == 1) {
      firstStepStarted.set_value();
      requested.get_future().wait();
      return true;
    }
    rendersBeforeSecondStep.set_value(rendersDone.load(std::memory_order_acquire));
    return false;
  });

  RenderRequest first(renderer, document);
  first.version = 1;
  worker.requestRender(first);
  const tests::HangGuard guard;
  ASSERT_EQ(firstStepStarted.get_future().wait_until(guard.deadline()), std::future_status::ready);
  ASSERT_TRUE(PollForResult([&] { return worker.pollResult(); }).has_value());

  RenderRequest second(renderer, document);
  second.version = 2;
  worker.requestRender(second);
  requested.set_value();
  std::future<int> done = rendersBeforeSecondStep.get_future();
  ASSERT_EQ(done.wait_until(guard.deadline()), std::future_status::ready);
  EXPECT_EQ(done.get(), 2) << "the waiting render must run before the next warmup step";
}

TEST(RenderWorkerTest, ShutdownDuringIdleWarmupStopsAfterTheRunningStep) {
  svg::SVGDocument document =
      svg::instantiateSubtree(R"svg(<rect width="16" height="16" fill="blue"/>)svg");
  document.setCanvasSize(16, 16);
  svg::Renderer renderer;
  std::atomic<int> steps{0};
  RenderWorker worker;
  // Never finishes, so only the shutdown can end it.
  worker.setIdleWarmup([&] {
    steps.fetch_add(1, std::memory_order_acq_rel);
    return true;
  });
  RenderRequest request(renderer, document);
  request.version = 1;
  worker.requestRender(request);
  const tests::HangGuard guard;
  ASSERT_TRUE(
      WaitUntil([&] { return steps.load(std::memory_order_acquire) >= 2; }, guard.deadline()));

  // Joins the worker, which returns only if it looks for the shutdown between two steps.
  worker.shutdown();
}

// Preemptive swap-in. When the worker finishes a
// render, the editor's main loop must learn about the result on the
// NEXT ImGui frame, not on the next mouse event. The mechanism is the
// `setWakeCallback` hook, which the worker invokes after every
// Busy→Done transition (`RenderWorker.cc` releases the mutex before
// firing it). The editor wires this to `glfwPostEmptyEvent` so a
// blocked `glfwWaitEvents` returns immediately.
//
// This test pins the invariant: post a render request, wait on a
// future signaled by the wake closure, and assert the wake fired
// before any `pollResult()` call. Without the wake (or if the worker
// regresses to firing it inside the lock + before state==Done), the
// future never completes and the test times out.
TEST(RenderWorkerTest, WakeCallbackFiresOnDoneTransitionBeforePollResult) {
  svg::SVGDocument document = svg::instantiateSubtree(R"svg(
    <rect id="r" x="0" y="0" width="16" height="16" fill="red" />
  )svg");
  document.setCanvasSize(32, 32);

  svg::Renderer renderer;
  // Wake state outlives the worker that calls into it.
  std::promise<void> wakeFired;
  std::atomic<int> wakeCount{0};
  RenderWorker renderWorker;

  renderWorker.setWakeCallback([&] {
    // First wake completes the promise; subsequent wakes (if any -
    // they shouldn't happen for a single request) just bump the count.
    const int prev = wakeCount.fetch_add(1, std::memory_order_acq_rel);
    if (prev == 0) {
      wakeFired.set_value();
    }
  });

  RenderRequest request(renderer, document);
  request.version = 1;
  renderWorker.requestRender(request);

  // Block on the wake. Without the callback, this would never fire and
  // the wait would end at the stall guard.
  auto wakeFuture = wakeFired.get_future();
  const auto status = wakeFuture.wait_until(tests::HangGuard().deadline());
  ASSERT_EQ(status, std::future_status::ready) << "wake callback never fired; M5 invariant broken.";

  // Wake fires after the Done transition, so pollResult() must now
  // return the result on the first call - no spinning needed.
  std::optional<RenderResult> result = renderWorker.pollResult();
  ASSERT_TRUE(result.has_value())
      << "pollResult returned nothing after wake fired; state machine bug.";

  // The wake is fired exactly once per Done transition.
  EXPECT_EQ(wakeCount.load(std::memory_order_acquire), 1);
}

#endif  // DONNER_THREADING_ENABLED

#if DONNER_THREADING_ENABLED
INSTANTIATE_TEST_SUITE_P(Modes, RenderWorkerModeTest,
                         ::testing::Values(RenderThreadMode::Dedicated, RenderThreadMode::Inline),
                         RenderThreadModeName);
#else
INSTANTIATE_TEST_SUITE_P(Modes, RenderWorkerModeTest, ::testing::Values(RenderThreadMode::Inline),
                         RenderThreadModeName);
#endif

}  // namespace
}  // namespace donner::editor
