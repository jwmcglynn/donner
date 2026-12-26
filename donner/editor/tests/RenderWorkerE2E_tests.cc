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

TEST(RenderWorkerE2ETest, BackgroundStickerDragPresentsLiveDeltaFromStaleCache) {
  const donner::tests::RequiredRunfile splashFile =
      donner::tests::ReadRequiredRunfile("donner_splash.svg");
  DONNER_REQUIRE_RUNFILE(splashFile);

  EditorApp app;
  ASSERT_TRUE(app.loadFromString(splashFile.contents));
  app.document().document().setCanvasSize(1784, 1024);

  std::optional<svg::SVGElement> backgroundPath =
      app.document().document().querySelector("#Background_sticker > path");
  if (!backgroundPath.has_value()) {
    backgroundPath = app.document().document().querySelector("#Background_sticker path");
  }
  ASSERT_TRUE(backgroundPath.has_value());
  const Entity backgroundEntity = backgroundPath->entity();
  app.setSelection(*backgroundPath);

  SelectTool selectTool;
  const Box2d selectedBounds = Box2d::FromXYWH(230.0, 80.0, 470.0, 410.0);
  ASSERT_TRUE(selectTool.tryStartRedragOnSelected(app, Vector2d(300.0, 200.0), MouseModifiers{},
                                                  std::span<const Box2d>(&selectedBounds, 1)));
  ASSERT_TRUE(selectTool.activeDragPreview().has_value());

  svg::Renderer renderer;
  RenderWorker renderWorker;
  RenderRequest request(renderer, app.document().document());
  request.version = 1;
  request.documentGeneration = app.document().documentGeneration();
  request.selectedEntity = backgroundEntity;
  request.dragPreview = RenderRequest::DragPreview{
      .entity = backgroundEntity,
      .interactionKind = svg::compositor::InteractionHint::ActiveDrag,
      .translation = selectTool.activeDragPreview()->translation,
      .documentFromCachedDocument = selectTool.activeDragPreview()->documentFromCachedDocument,
      .dragGeneration = selectTool.activeDragPreview()->dragGeneration,
  };
  renderWorker.requestRender(request);

  std::optional<RenderResult> result = WaitForRenderResult(renderWorker);
  ASSERT_TRUE(result.has_value());
  ASSERT_TRUE(result->compositedPreview.has_value());
  ASSERT_TRUE(result->compositedPreview->representedDragPreview.has_value());
  EXPECT_EQ(result->compositedPreview->representedDragPreview->translation, Vector2d::Zero());

  CompositedPresentation presentation;
  presentation.noteCachedTextures(
      result->compositedPreview->entity, result->version, app.document().document().canvasSize(),
      SelectTool::ActiveDragPreview{
          .entity = result->compositedPreview->representedDragPreview->entity,
          .translation = result->compositedPreview->representedDragPreview->translation,
          .dragGeneration = result->compositedPreview->representedDragPreview->dragGeneration,
      });

  selectTool.onMouseMove(app, Vector2d(312.0, 204.0), /*buttonHeld=*/true);
  ASSERT_TRUE(selectTool.activeDragPreview().has_value());
  const SelectTool::ActiveDragPreview activeDrag = *selectTool.activeDragPreview();
  ASSERT_EQ(activeDrag.entity, backgroundEntity);
  EXPECT_EQ(activeDrag.translation, Vector2d(12.0, 4.0));

  const std::optional<SelectTool::ActiveDragPreview> displayedDrag =
      presentation.presentationPreview(activeDrag);
  ASSERT_TRUE(displayedDrag.has_value());
  EXPECT_EQ(displayedDrag->translation, Vector2d::Zero());

  const auto dragTileIt =
      std::find_if(result->compositedPreview->tiles.begin(), result->compositedPreview->tiles.end(),
                   [](const RenderResult::CompositedTile& tile) { return tile.isDragTarget; });
  ASSERT_NE(dragTileIt, result->compositedPreview->tiles.end());

  const PresentedFrameTileGeometry tile{
      .canvasOffsetDoc = dragTileIt->canvasOffsetDoc,
      .bitmapDimsDoc = dragTileIt->bitmapDimsDoc,
      .dragTranslationDoc = dragTileIt->dragTranslationDoc,
      .isDragTarget = dragTileIt->isDragTarget,
  };
  const std::optional<PresentedDragBaseline> baseline = PresentedDragBaseline{
      .entity = activeDrag.entity,
      .representedTranslationDoc = displayedDrag->translation,
      .activeTranslationDoc = activeDrag.translation,
  };
  EXPECT_EQ(ResolvePresentedTileDragTranslation(tile, baseline), activeDrag.translation)
      << "A stale promoted #Background_sticker tile must move at the current mouse delta, not wait "
         "for the next worker result.";
}

// FAITHFUL editor-level repro for the rotate/scale lockstep regression. Drives a
// REAL resize (scale) drag through SelectTool (onMouseDown on the selection's
// corner handle + onMouseMove), posts the worker request the editor would
// (capture), then advances the drag one more LIVE frame WITHOUT a new worker
// render and checks the presented drag-target tile tracks the live affine in
// lockstep - exactly what the editor does between async captures. Compositor-unit
// repros pass; this exercises the async presentation telescoping that those
// can't see. Diagnostic for now: prints the telescoped transforms.
TEST(RenderWorkerE2ETest, AffineScaleDragTileTracksLiveTransformInLockstep) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 64 64">
      <rect id="target" x="8" y="8" width="16" height="16" fill="red"/>
    </svg>
  )svg"));
  app.document().document().setCanvasSize(64, 64);
  auto target = app.document().document().querySelector("#target");
  ASSERT_TRUE(target.has_value());
  const Entity targetEntity = target->entity();
  app.setSelection(*target);

  SelectTool selectTool;
  // Grab the selection's bottom-right corner handle to start a resize/scale.
  selectTool.onMouseDown(app, Vector2d(24.0, 24.0), MouseModifiers{});
  selectTool.onMouseMove(app, Vector2d(40.0, 40.0), /*buttonHeld=*/true);
  ASSERT_TRUE(app.flushFrame());
  ASSERT_TRUE(selectTool.activeDragPreview().has_value());
  const SelectTool::ActiveDragPreview capturedDrag = *selectTool.activeDragPreview();
  ASSERT_FALSE(capturedDrag.documentFromCachedDocument.isTranslation())
      << "corner-handle drag should be a genuine affine, not a translation";

  svg::Renderer renderer;
  RenderWorker renderWorker;
  RenderRequest request(renderer, app.document().document());
  request.version = app.document().documentGeneration();
  request.documentGeneration = app.document().documentGeneration();
  request.selectedEntity = targetEntity;
  request.dragPreview = RenderRequest::DragPreview{
      .entity = targetEntity,
      .interactionKind = svg::compositor::InteractionHint::ActiveDrag,
      .translation = capturedDrag.translation,
      .documentFromCachedDocument = capturedDrag.documentFromCachedDocument,
      .dragGeneration = capturedDrag.dragGeneration,
  };
  renderWorker.requestRender(request);
  const std::optional<RenderResult> result = WaitForRenderResult(renderWorker);
  ASSERT_TRUE(result.has_value());
  ASSERT_TRUE(result->compositedPreview.has_value());
  ASSERT_TRUE(result->compositedPreview->representedDragPreview.has_value());

  const auto& represented = *result->compositedPreview->representedDragPreview;
  CompositedPresentation presentation;
  presentation.noteCachedTextures(
      result->compositedPreview->entity, result->version, app.document().document().canvasSize(),
      SelectTool::ActiveDragPreview{
          .entity = represented.entity,
          .translation = represented.translation,
          .documentFromCachedDocument = represented.documentFromCachedDocument,
          .dragGeneration = represented.dragGeneration,
      });

  // Advance the drag one more LIVE frame, with NO new worker render.
  selectTool.onMouseMove(app, Vector2d(48.0, 48.0), /*buttonHeld=*/true);
  ASSERT_TRUE(selectTool.activeDragPreview().has_value());
  const SelectTool::ActiveDragPreview activeDrag = *selectTool.activeDragPreview();
  const std::optional<SelectTool::ActiveDragPreview> displayedDrag =
      presentation.presentationPreview(activeDrag);
  ASSERT_TRUE(displayedDrag.has_value());

  const auto dragTileIt =
      std::find_if(result->compositedPreview->tiles.begin(), result->compositedPreview->tiles.end(),
                   [](const RenderResult::CompositedTile& tile) { return tile.isDragTarget; });
  ASSERT_NE(dragTileIt, result->compositedPreview->tiles.end());

  const PresentedFrameTileGeometry tile{
      .canvasOffsetDoc = dragTileIt->canvasOffsetDoc,
      .bitmapDimsDoc = dragTileIt->bitmapDimsDoc,
      .dragTranslationDoc = dragTileIt->dragTranslationDoc,
      .documentFromCachedDocument = dragTileIt->documentFromCachedDocument,
      .isDragTarget = true,
  };
  const std::optional<PresentedDragBaseline> baseline = PresentedDragBaseline{
      .entity = activeDrag.entity,
      .representedTranslationDoc = displayedDrag->translation,
      .activeTranslationDoc = activeDrag.translation,
      .representedDocumentFromCachedDocument = displayedDrag->documentFromCachedDocument,
      .activeDocumentFromCachedDocument = activeDrag.documentFromCachedDocument,
  };
  // The drag bitmap was rasterized at the REPRESENTED transform, so a shape
  // point lands in the bitmap at `represented(p)`. Presenting it applies
  // `effective`, so on screen it lands at `effective(represented(p))`. Lockstep
  // means that equals the LIVE position `active(p)` for every shape point.
  // Comparing the padded bitmap box to the unpadded shape box is wrong: the box
  // carries rasterize padding.
  const Transform2d activeDocumentFromRepresentedDocument =
      ResolvePresentedTileDocumentTransform(tile, baseline);
  for (const Vector2d p : {Vector2d(8.0, 8.0), Vector2d(24.0, 24.0), Vector2d(16.0, 16.0)}) {
    const Vector2d presented = activeDocumentFromRepresentedDocument.transformPosition(
        displayedDrag->documentFromCachedDocument.transformPosition(p));
    const Vector2d live = activeDrag.documentFromCachedDocument.transformPosition(p);
    EXPECT_NEAR(presented.x, live.x, 1e-6) << "presented shape lags live scale at " << p << " (x)";
    EXPECT_NEAR(presented.y, live.y, 1e-6) << "presented shape lags live scale at " << p << " (y)";
  }
}

TEST(RenderWorkerE2ETest, SchedulerAffineScaleCaptureRerasterizesDragTargetTile) {
  svg::SVGDocument document = svg::instantiateSubtree(R"svg(
    <rect id="target" x="8" y="8" width="16" height="16" fill="red"/>
  )svg");
  document.setCanvasSize(64, 64);

  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());
  const Entity targetEntity = target->entity();

  EditorRasterViewport rasterViewport;
  rasterViewport.documentRect = Box2d::FromXYWH(0.0, 0.0, 64.0, 64.0);
  rasterViewport.outputSizePx = Vector2i(64, 64);
  rasterViewport.semanticCanvasSizePx = Vector2i(64, 64);
  rasterViewport.outputFromDocument = Transform2d();
  rasterViewport.viewportBounded = false;

  svg::Renderer renderer;
  RenderWorker renderWorker;
  PresentationRenderScheduler scheduler;
  CompositedPresentation presentation;
  constexpr std::uint64_t kDragGeneration = 7;

  const auto scheduleAndRender = [&](std::uint64_t version,
                                     const SelectTool::ActiveDragPreview& activePreview) {
    const PresentationRenderScheduleDecision decision =
        scheduler.evaluate(presentation, PresentationRenderScheduleInput{
                                             .selectedEntity = targetEntity,
                                             .activeDragPreview = activePreview,
                                             .currentVersion = version,
                                             .currentCanvasSize = rasterViewport.outputSizePx,
                                             .currentRasterViewport = rasterViewport,
                                         });
    EXPECT_TRUE(decision.needsCompositedLayerCapture);
    EXPECT_TRUE(decision.shouldRequestRender());
    EXPECT_TRUE(decision.dragPreview.has_value());

    RenderRequest request(renderer, document);
    request.version = version;
    request.documentGeneration = 1;
    request.rasterViewport = rasterViewport;
    request.selectedEntity = targetEntity;
    request.dragPreview = decision.dragPreview;
    renderWorker.requestRender(request);
    return WaitForRenderResult(renderWorker);
  };

  const SelectTool::ActiveDragPreview representedDrag{
      .entity = targetEntity,
      .documentFromCachedDocument = Transform2d(),
      .dragGeneration = kDragGeneration,
  };
  const std::optional<RenderResult> representedResult =
      scheduleAndRender(/*version=*/1, representedDrag);
  ASSERT_TRUE(representedResult.has_value());
  ASSERT_TRUE(representedResult->compositedPreview.has_value());
  ASSERT_TRUE(representedResult->compositedPreview->representedDragPreview.has_value());
  const auto findDragTile = [targetEntity](const RenderResult::CompositedPreview& preview) {
    return std::find_if(preview.tiles.begin(), preview.tiles.end(),
                        [targetEntity](const RenderResult::CompositedTile& tile) {
                          return tile.isDragTarget && tile.layerEntity == targetEntity;
                        });
  };
  const auto representedTile = findDragTile(*representedResult->compositedPreview);
  ASSERT_NE(representedTile, representedResult->compositedPreview->tiles.end());
  ASSERT_TRUE(HasPresentationPayload(*representedTile));

  const auto& represented = *representedResult->compositedPreview->representedDragPreview;
  presentation.noteCachedTextures(
      representedResult->compositedPreview->entity, representedResult->version,
      rasterViewport.outputSizePx,
      SelectTool::ActiveDragPreview{
          .entity = represented.entity,
          .extraEntities = represented.extraEntities,
          .translation = represented.translation,
          .documentFromCachedDocument = represented.documentFromCachedDocument,
          .dragGeneration = represented.dragGeneration,
      });
  scheduler.noteRenderCompleted(representedResult->version, rasterViewport.outputSizePx,
                                rasterViewport);

  const Transform2d liveDocumentFromCachedDocument = Transform2d::Scale(Vector2d(2.0, 2.0));
  AsGraphicsElement(*target).setTransform(liveDocumentFromCachedDocument);
  const SelectTool::ActiveDragPreview activeDrag{
      .entity = targetEntity,
      .documentFromCachedDocument = liveDocumentFromCachedDocument,
      .dragGeneration = kDragGeneration,
  };
  const std::optional<RenderResult> activeResult = scheduleAndRender(/*version=*/2, activeDrag);
  ASSERT_TRUE(activeResult.has_value());
  ASSERT_TRUE(activeResult->compositedPreview.has_value());
  const auto activeTile = findDragTile(*activeResult->compositedPreview);
  ASSERT_NE(activeTile, activeResult->compositedPreview->tiles.end());

  EXPECT_TRUE(HasPresentationPayload(*activeTile))
      << "A scheduler-requested affine capture must publish fresh pixels for the drag target.";
  EXPECT_GT(activeTile->generation, representedTile->generation)
      << "The editor keys presentation textures by tile generation, so a crisp affine recapture "
         "must advance the drag-target generation before the represented transform advances.";
}

// Regression: bumping `version` every drag frame (as `AsyncSVGDocument::
// flushFrame` does) must NOT trigger `CompositorController::resetAllLayers()`.
// Before the fix that introduced `documentGeneration_`, the worker compared
// `request.version` against its cached snapshot and ran `resetAllLayers()`
// every time they differed - i.e. on every drag frame. The reset tore down
// `activeHints_` mid-drag, dropped every `ScopedCompositorHint`, and
// occasionally crashed in `~ScopedCompositorHint` via `registry_->valid()` /
// `try_get<CompositorHintComponent>` when the registry was in a transient
// state from a concurrent re-resolve. The fix gates reset on
// `documentGeneration` (bumped ONLY on document replacement); this test
// drives many drag frames with bumped `version` but identical
// `documentGeneration` and asserts the reset counter stays at zero.
TEST(RenderWorkerTest, DragFrameVersionBumpDoesNotResetCompositor) {
  svg::SVGDocument document = svg::instantiateSubtree(R"svg(
    <rect id="target" x="0" y="0" width="16" height="16" fill="red" />
  )svg");
  document.setCanvasSize(64, 64);

  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());
  const Entity entity = target->entity();

  svg::Renderer renderer;
  RenderWorker renderWorker;

  const auto waitForResult = [&]() {
    std::optional<RenderResult> result;
    if (!result.has_value()) {
      result = WaitForRenderResult(renderWorker);
    }
    return result;
  };

  // Pre-warm render so the compositor has state worth preserving.
  {
    RenderRequest request(renderer, document);
    request.version = 1;
    request.documentGeneration = 1;
    request.selectedEntity = entity;
    request.dragPreview = RenderRequest::DragPreview{
        .entity = entity,
        .interactionKind = svg::compositor::InteractionHint::Selection,
    };
    renderWorker.requestRender(request);
  }
  ASSERT_TRUE(waitForResult().has_value());
  // Compositor was just created; no reset has fired yet.
  EXPECT_EQ(renderWorker.compositorResetCountForTesting(), 0u);

  // Simulate a sequence of drag frames: `version` bumps each time (as
  // `flushFrame` does when a `SetTransformCommand` is applied), but
  // `documentGeneration` stays at 1 - no document replacement occurred.
  constexpr int kDragFrames = 10;
  for (int i = 0; i < kDragFrames; ++i) {
    AsGraphicsElement(*target).setTransform(
        Transform2d::Translate(Vector2d(static_cast<double>(i + 1), 0.0)));
    RenderRequest request(renderer, document);
    request.version = static_cast<std::uint64_t>(i + 2);
    request.documentGeneration = 1;
    request.selectedEntity = entity;
    request.dragPreview = RenderRequest::DragPreview{
        .entity = entity,
        .interactionKind = svg::compositor::InteractionHint::ActiveDrag,
    };
    renderWorker.requestRender(request);
    ASSERT_TRUE(waitForResult().has_value()) << "drag frame " << i;
  }

  // Critical assertion: `resetAllLayers` was never called, despite `version`
  // having bumped `kDragFrames` times. A regressed gate (e.g. comparing
  // `version` instead of `documentGeneration`) would trip this on the first
  // drag frame.
  EXPECT_EQ(renderWorker.compositorResetCountForTesting(), 0u)
      << "compositor was reset " << renderWorker.compositorResetCountForTesting()
      << " times during drag - the `documentGeneration` vs `frameVersion` gate regressed";

  // Bumping `documentGeneration` (e.g. source-pane reparse) *should* fire a
  // reset, exactly once - sanity check on the positive half of the contract.
  {
    RenderRequest request(renderer, document);
    request.version = 100;
    request.documentGeneration = 2;
    request.selectedEntity = entity;
    renderWorker.requestRender(request);
  }
  ASSERT_TRUE(waitForResult().has_value());
  EXPECT_EQ(renderWorker.compositorResetCountForTesting(), 1u)
      << "bumping documentGeneration must trigger exactly one reset";
}

using FastPathCounters = svg::compositor::CompositorController::FastPathCounters;
using RenderFrameStats = svg::compositor::CompositorController::RenderFrameStats;

/// Field-wise increase of the compositor's lifetime fast-path counters between two snapshots.
FastPathCounters FastPathCounterIncrease(const FastPathCounters& before,
                                         const FastPathCounters& after) {
  return FastPathCounters{
      .fastPathFrames = after.fastPathFrames - before.fastPathFrames,
      .slowPathFramesWithDirty = after.slowPathFramesWithDirty - before.slowPathFramesWithDirty,
      .noDirtyFrames = after.noDirtyFrames - before.noDirtyFrames,
      .segmentResyncRebuilds = after.segmentResyncRebuilds - before.segmentResyncRebuilds,
      .paintOrderSnapshots = after.paintOrderSnapshots - before.paintOrderSnapshots,
  };
}

/// Matches fast-path counters equal to \p expected in every field.
auto FastPathCountersEq(const FastPathCounters& expected) {
  return ::testing::FieldsAre(expected.fastPathFrames, expected.slowPathFramesWithDirty,
                              expected.noDirtyFrames, expected.segmentResyncRebuilds,
                              expected.paintOrderSnapshots);
}

/// Matches frame statistics with the given tile counts.
auto TileCountsAre(int damagePatchTileCount, int cachedTileCount, int immediateTileCount,
                   int maskedChildComposeTileCount) {
  return AllOf(
      Field("damagePatchTileCount", &RenderFrameStats::damagePatchTileCount, damagePatchTileCount),
      Field("cachedTileCount", &RenderFrameStats::cachedTileCount, cachedTileCount),
      Field("immediateTileCount", &RenderFrameStats::immediateTileCount, immediateTileCount),
      Field("maskedChildComposeTileCount", &RenderFrameStats::maskedChildComposeTileCount,
            maskedChildComposeTileCount));
}

/// Every compositor render counts exactly one of a fast-path frame, a slow-path frame or a frame
/// with nothing dirty, so a result's fast-path delta and its render count cover the same renders.
auto CountsOneFramePerRender() {
  return ::testing::Truly([](const RenderResult& result) {
    const FastPathCounters& delta = result.compositorFastPathDelta;
    return delta.fastPathFrames + delta.slowPathFramesWithDirty + delta.noDirtyFrames ==
           static_cast<std::uint64_t>(result.compositorRenderCount);
  });
}

TEST(RenderWorkerTest, CombineIterationRenderFrameStatsSumsPerRenderWork) {
  RenderFrameStats earlier;
  earlier.cachedRasterizeMs = 2.0;
  earlier.cachedTileCount = 3;
  earlier.damagePatchTileCount = 1;
  earlier.immediateTileCount = 1;
  earlier.offscreenRecycleCount = 4;
  earlier.offscreenRecycleTotal = 10;
  RenderFrameStats last;
  last.cachedRasterizeMs = 0.5;
  last.cachedTileCount = 1;
  last.maskedChildComposeTileCount = 1;
  last.offscreenRecycleCount = 1;
  last.offscreenRecycleTotal = 11;

  EXPECT_THAT(CombineIterationRenderFrameStats(std::nullopt, last),
              AllOf(TileCountsAre(0, 1, 0, 1),
                    Field("offscreenRecycleTotal", &RenderFrameStats::offscreenRecycleTotal, 11)));
  EXPECT_THAT(CombineIterationRenderFrameStats(earlier, last),
              AllOf(TileCountsAre(1, 4, 1, 1),
                    Field("cachedRasterizeMs", &RenderFrameStats::cachedRasterizeMs, 2.5),
                    Field("offscreenRecycleCount", &RenderFrameStats::offscreenRecycleCount, 5),
                    Field("offscreenRecycleTotal", &RenderFrameStats::offscreenRecycleTotal, 11)));
}

// Browser telemetry publishes each worker result's own compositor counters and tile counts, so
// every result of a masked child's held drag must carry exactly the compositor's work for that
// result's renders.
TEST(RenderWorkerTest, MaskedChildHeldDragResultsReportTheirCompositorCounters) {
  svg::Renderer renderer;
  if (!renderer.requiresTextureSnapshotPresentation()) {
    GTEST_SKIP() << "Geode texture presentation is unavailable in this configuration";
  }
  const donner::tests::RequiredRunfile source =
      donner::tests::ReadRequiredRunfile("geode_splash.svg");
  DONNER_REQUIRE_RUNFILE(source);
  svg::SVGDocument document = ParseFullSvgDocument(source.contents);
  document.setCanvasSize(1536, 1024);
  // The masked crown face the browser drag test selects. It stays inside its masked owner tile.
  const std::optional<svg::SVGElement> target = document.querySelector("#central-crown-face-3");
  ASSERT_TRUE(target.has_value());
  const Entity entity = target->entity();

  RenderWorker renderWorker;
  std::uint64_t version = 0;
  struct Rendered {
    std::optional<RenderResult> result;
    FastPathCounters compositorIncrease;
  };
  const auto render = [&](svg::compositor::InteractionHint interactionKind,
                          Vector2d dragTranslation, bool captureCpuSnapshot = false) {
    const FastPathCounters before = renderWorker.compositorFastPathCountersForTesting();
    RenderRequest request(renderer, document);
    request.version = ++version;
    request.documentGeneration = 1;
    request.selectedEntity = entity;
    request.dragPreview = RenderRequest::DragPreview{
        .entity = entity,
        .interactionKind = interactionKind,
        .translation = dragTranslation,
        .dragGeneration = interactionKind == svg::compositor::InteractionHint::ActiveDrag ? 1u : 0u,
    };
    request.captureCpuSnapshot = captureCpuSnapshot;
    renderWorker.requestRender(request);
    Rendered rendered{.result = WaitForRenderResult(renderWorker)};
    rendered.compositorIncrease =
        FastPathCounterIncrease(before, renderWorker.compositorFastPathCountersForTesting());
    return rendered;
  };
  // Checks that a result's counters are the compositor's own for its renders.
  const auto expectOwnCounters = [](const Rendered& rendered) {
    EXPECT_THAT(rendered.result->compositorFastPathDelta,
                FastPathCountersEq(rendered.compositorIncrease));
    EXPECT_THAT(*rendered.result, CountsOneFramePerRender())
        << "renders=" << rendered.result->compositorRenderCount
        << " delta=" << ::testing::PrintToString(rendered.result->compositorFastPathDelta);
  };

  const Rendered selected = render(svg::compositor::InteractionHint::Selection, Vector2d::Zero());
  ASSERT_THAT(selected.result, ::testing::Optional(::testing::_));
  expectOwnCounters(selected);
  const Rendered dragStart = render(svg::compositor::InteractionHint::ActiveDrag, Vector2d::Zero());
  ASSERT_THAT(dragStart.result, ::testing::Optional(::testing::_));
  expectOwnCounters(dragStart);
  EXPECT_THAT(dragStart.result->compositorFastPathDelta,
              ::testing::FieldsAre(0u, 0u, 1u, ::testing::_, ::testing::_))
      << "the drag start changes nothing";
  EXPECT_THAT(dragStart.result->compositorFrameStats, TileCountsAre(0, 0, 0, 0))
      << "the drag start rasterizes no tile";

  for (const double x : {4.0, 8.0, 12.0}) {
    SCOPED_TRACE(testing::Message() << "held move to x=" << x);
    SetGraphicsElementTranslation(*target, Vector2d(x, 0.0));
    const Rendered held = render(svg::compositor::InteractionHint::ActiveDrag, Vector2d(x, 0.0));
    ASSERT_THAT(held.result, ::testing::Optional(::testing::_));
    expectOwnCounters(held);
    EXPECT_THAT(held.result->compositorFastPathDelta,
                ::testing::FieldsAre(1u, 0u, 0u, ::testing::_, ::testing::_))
        << "a held move of a masked child must take the fast path once, without the slow path";
    EXPECT_EQ(held.result->compositorRenderCount, 1);
    EXPECT_THAT(held.result->compositorFrameStats, TileCountsAre(1, 1, 0, 0))
        << "the held move rasterizes only the damage patch of its owning masked tile";
    ASSERT_THAT(held.result->compositedPreview, ::testing::Optional(::testing::_));
    EXPECT_THAT(held.result->compositedPreview->tiles, ::testing::Not(::testing::IsEmpty()));
    EXPECT_EQ(held.result->compositorFrameStats.mainComposeCount, 0)
        << "tiles present the held move, so composing the main frame as well is unused work";
  }

  // A capture during the same drag reads the main frame, so it composes again from the tiles the
  // held moves patched, and must equal a full redraw of the moved document.
  const Rendered captured =
      render(svg::compositor::InteractionHint::ActiveDrag, Vector2d(12.0, 0.0), true);
  ASSERT_THAT(captured.result, ::testing::Optional(::testing::_));
  EXPECT_EQ(captured.result->compositorFrameStats.mainComposeCount, 1);
  ASSERT_THAT(captured.result->bitmap.pixels, ::testing::Not(::testing::IsEmpty()));
  svg::Renderer referenceRenderer;
  RenderWorker referenceRenderWorker;
  referenceRenderWorker.setCompositedRenderingMode(CompositedRenderingMode::Off);
  RenderRequest referenceRequest(referenceRenderer, document);
  referenceRequest.version = 1;
  referenceRequest.documentGeneration = 1;
  referenceRequest.captureCpuSnapshot = true;
  referenceRenderWorker.requestRender(referenceRequest);
  const auto reference = WaitForRenderResult(referenceRenderWorker);
  ASSERT_THAT(reference, ::testing::Optional(::testing::_));
  tests::CompareBitmapToBitmap(captured.result->bitmap, reference->bitmap,
                               "masked_child_held_drag_capture", tests::PixelmatchIdentityParams());

  const Rendered release = render(svg::compositor::InteractionHint::Selection, Vector2d::Zero());
  ASSERT_THAT(release.result, ::testing::Optional(::testing::_));
  expectOwnCounters(release);
  EXPECT_EQ(release.result->compositorFrameStats.mainComposeCount, 1)
      << "the frame after the drag composes the main frame again";
}

// The geometry debug overlay draws one flat frame and asks for no interaction layers, so a drag
// that otherwise stays in its owning tiles must still compose and present that frame.
TEST(RenderWorkerTest, GeometryDebugOverlayPresentsAFlatFrameDuringAnOwningTilesDrag) {
  svg::Renderer renderer;
  renderer.setDebugGeometryOverlay(true);
  const bool geometryOverlaySupported = renderer.debugGeometryOverlay();
  renderer.setDebugGeometryOverlay(false);
  if (!geometryOverlaySupported) {
    GTEST_SKIP() << "The geometry debug overlay is unavailable in this configuration";
  }
  svg::SVGDocument document = svg::instantiateSubtree(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 64 64">
      <defs><mask id="m"><rect width="64" height="64" fill="white"/></mask></defs>
      <g mask="url(#m)">
        <rect x="4" y="4" width="56" height="56" fill="blue"/>
        <rect id="target" x="8" y="8" width="24" height="20" fill="red"/>
      </g>
    </svg>
  )svg");
  document.setCanvasSize(64, 64);
  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());
  const Entity entity = target->entity();

  RenderWorker renderWorker;
  std::uint64_t version = 0;
  const auto renderDrag = [&](double x) {
    SetGraphicsElementTranslation(*target, Vector2d(x, 0.0));
    RenderRequest request(renderer, document);
    request.version = ++version;
    request.documentGeneration = 1;
    request.selectedEntity = entity;
    request.dragPreview = RenderRequest::DragPreview{
        .entity = entity,
        .interactionKind = svg::compositor::InteractionHint::ActiveDrag,
        .translation = Vector2d(x, 0.0),
        .dragGeneration = 1u,
    };
    renderWorker.requestRender(request);
    return WaitForRenderResult(renderWorker);
  };
  ASSERT_THAT(renderDrag(0.0), ::testing::Optional(::testing::_));
  ASSERT_THAT(renderDrag(0.0), ::testing::Optional(::testing::_));
  const auto held = renderDrag(4.0);
  ASSERT_THAT(held, ::testing::Optional(::testing::_));
  ASSERT_EQ(held->compositorFrameStats.mainComposeCount, 0)
      << "premise: without the overlay the held move is presented from tiles alone";

  renderWorker.setGeometryDebugOverlayEnabled(true);
  const auto debugHeld = renderDrag(8.0);
  ASSERT_THAT(debugHeld, ::testing::Optional(::testing::_));
  ASSERT_THAT(debugHeld->compositedPreview, ::testing::Optional(::testing::_));
  ASSERT_EQ(debugHeld->compositedPreview->tiles.size(), 1u);
  EXPECT_EQ(debugHeld->compositedPreview->tiles.front().id, "geometry-debug-flat");
}

// An iteration that renders the compositor twice reports both renders in its counters and tile
// counts. A pending style write refuses the promotion until a render has prepared the document, so
// the worker renders once, promotes the selected shape, and renders again.
TEST(RenderWorkerTest, TwoRenderIterationReportsBothRenders) {
  svg::SVGDocument document = svg::instantiateSubtree(R"svg(
    <rect id="other" x="40" y="40" width="16" height="16" fill="blue" />
    <rect id="target" x="0" y="0" width="16" height="16" fill="red" />
  )svg");
  document.setCanvasSize(64, 64);
  const auto target = document.querySelector("#target");
  const auto other = document.querySelector("#other");
  ASSERT_TRUE(target.has_value());
  ASSERT_TRUE(other.has_value());
  const Entity entity = target->entity();

  svg::Renderer renderer;
  RenderWorker renderWorker;
  RenderRequest cold(renderer, document);
  cold.version = 1;
  cold.documentGeneration = 1;
  renderWorker.requestRender(cold);
  ASSERT_THAT(WaitForRenderResult(renderWorker), ::testing::Optional(::testing::_));

  AsGraphicsElement(*other).setStyle("opacity:0.5");
  RenderRequest selected(renderer, document);
  selected.version = 2;
  selected.documentGeneration = 1;
  selected.selectedEntity = entity;
  selected.dragPreview = RenderRequest::DragPreview{
      .entity = entity,
      .interactionKind = svg::compositor::InteractionHint::Selection,
  };
  renderWorker.requestRender(selected);
  const std::optional<RenderResult> result = WaitForRenderResult(renderWorker);
  ASSERT_THAT(result, ::testing::Optional(::testing::_));
  EXPECT_EQ(result->compositorRenderCount, 2)
      << "the selected shape is promoted only after the first render prepares the style write";
  EXPECT_THAT(*result, CountsOneFramePerRender())
      << "delta=" << ::testing::PrintToString(result->compositorFastPathDelta);
  const RenderFrameStats lastRender = renderWorker.compositorRenderFrameStats();
  EXPECT_THAT(result->compositorFrameStats.cachedTileCount +
                  result->compositorFrameStats.immediateTileCount,
              Gt(lastRender.cachedTileCount + lastRender.immediateTileCount))
      << "the result counts the first render's tiles as well as the last render's";
}

// End-to-end drag-latency harness that FAITHFULLY mirrors the real
// editor's click-drag sequence - critically, it does NOT fake a
// Selection-hint prewarm that the editor never actually fires. The
// editor's flow on mouse-down → drag is:
//
//   Frame 0 (page load): RenderRequest with no selectedEntity and no
//     dragPreview. Compositor takes the cold-render path, draws the
//     correct full document, then warms mandatory filter layers and static
//     segments before publishing the first paint-order tile set. This avoids
//     ever presenting a monolithic full-canvas fallback in On mode.
//
//   Frame 1 (click-then-drag, one UI frame): user clicks a letter →
//     SelectTool sets selection + dragState in the same event. By the
//     next UI-thread tick, `SelectTool::activeDragPreview()` already
//     returns non-null, so the editor's RenderCoordinator fires a
//     RenderRequest with `dragPreview={letter, ActiveDrag}` - NEVER
//     a Selection-hint prewarm in this path (see SelectTool.cc:260
//     and RenderCoordinator.cc:207). The compositor promotes letter
//     for the first time on this frame, and if it rebuilds all
//     segments on the layer-set change, that's the 3-4 second freeze
//     the user feels.
//
//   Frames 2..N (drag mouse-move): same `dragPreview={letter,ActiveDrag}`
//     each frame, with an intervening `SetTransformCommand` via the
//     mutation queue. Should hit the fast path (pure translation,
//     single-entity layer) and render in ~1 ms.
struct EndToEndDragStats {
  double coldRenderMs = 0.0;
  double clickToFirstPixelMs = 0.0;  // THE critical latency.
  double steadyAvgMs = 0.0;
  double steadyMaxMs = 0.0;
  int steadyFrames = 0;
};

// Runs the harness following the EXACT editor flow:
//   Frame 0: no selection, no drag (page-load render).
//   Frame 1: user clicks → selectedEntity + dragPreview(ActiveDrag) set
//            in the same render request. Mouse has moved enough to set
//            transform.
//   Frames 2..: drag mouse-move frames.
//
// No phantom prewarm - the editor's RenderCoordinator doesn't fire
// one on click-drag (see `activeDragPreview()` returning non-null
// immediately after mouse-down sets `dragState_`).
EndToEndDragStats RunEditorFlowDragHarness(AsyncSVGDocument& asyncDoc, svg::Renderer& renderer,
                                           Entity targetEntity, svg::SVGElement target,
                                           int steadyFrames = 20) {
  using Clock = std::chrono::steady_clock;
  const auto elapsedMs = [](Clock::time_point start) {
    return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
  };

  RenderWorker renderWorker;

  const auto waitForResult = [&]() -> std::optional<RenderResult> {
    return WaitForRenderResult(renderWorker);
  };

  const auto postRequest = [&](uint64_t version, bool hasSelection, bool hasDrag) {
    RenderRequest request(renderer, asyncDoc.document());
    request.version = version;
    request.documentGeneration = asyncDoc.documentGeneration();
    request.structuralRemap = asyncDoc.consumePendingStructuralRemap();
    if (hasSelection) {
      request.selectedEntity = targetEntity;
    }
    if (hasDrag) {
      request.dragPreview = RenderRequest::DragPreview{
          .entity = targetEntity,
          .interactionKind = svg::compositor::InteractionHint::ActiveDrag,
      };
    }
    renderWorker.requestRender(request);
  };

  EndToEndDragStats stats;

  // Phase 0 - page-load cold render. No selection, no drag. This is
  // what runs while the editor initializes and before the user clicks.
  {
    const auto t = Clock::now();
    postRequest(/*version=*/1, /*hasSelection=*/false, /*hasDrag=*/false);
    auto result = waitForResult();
    stats.coldRenderMs = elapsedMs(t);
    EXPECT_TRUE(result.has_value()) << "cold page-load render didn't land";
  }

  // Phase 1 - click-then-drag, one frame. User's mouse-down sets the
  // drag target; RenderCoordinator fires this render with both
  // `selectedEntity` AND `dragPreview.ActiveDrag` set to the same
  // entity. DOM transform has just been updated by the first mouse-
  // move's SetTransformCommand. THIS is the "click → first pixel with
  // moved shape" latency the user directly feels.
  {
    SetGraphicsElementTranslation(target, Vector2d(4.0, 0.0));
    const auto t = Clock::now();
    postRequest(/*version=*/2, /*hasSelection=*/true, /*hasDrag=*/true);
    auto result = waitForResult();
    stats.clickToFirstPixelMs = elapsedMs(t);
    EXPECT_TRUE(result.has_value()) << "click-then-drag render didn't land";
  }

  // Phase 2 - steady-state drag frames. Pure-translation transform
  // mutations, same selection + drag entity every frame. Compositor
  // fast path should fire.
  double steadyTotal = 0.0;
  for (int i = 0; i < steadyFrames; ++i) {
    SetGraphicsElementTranslation(target, Vector2d(static_cast<double>(i + 2) * 4.0, 0.0));
    const auto t = Clock::now();
    postRequest(/*version=*/static_cast<uint64_t>(3 + i), /*hasSelection=*/true,
                /*hasDrag=*/true);
    auto result = waitForResult();
    const double frameMs = elapsedMs(t);
    steadyTotal += frameMs;
    stats.steadyMaxMs = std::max(stats.steadyMaxMs, frameMs);
    EXPECT_TRUE(result.has_value()) << "steady drag frame " << i << " didn't land";
  }
  stats.steadyFrames = steadyFrames;
  stats.steadyAvgMs = steadyTotal / steadyFrames;

  return stats;
}

// Faithful-to-editor per-frame stats: the `EndToEndDragStats` above
// measures only the async-renderer round-trip. The real editor's
// main thread *additionally* synchronously captures the selection
// chrome overlay every frame where the selection, canvas size, or
// document version changed - and during a drag, the version bumps
// each mouse-move, so the overlay capture runs every frame.
// `RunFaithfulEditorFrameDragHarness` measures THAT too, so the
// test numbers match what the user feels when they drag.
struct FaithfulFrameDragStats {
  double coldRenderMs = 0.0;
  double clickToFirstPixelMs = 0.0;
  double steadyAvgMs = 0.0;
  double steadyMaxMs = 0.0;
  double overlayAvgMs = 0.0;
  double overlayMaxMs = 0.0;
  double workerAvgMs = 0.0;
  double workerMaxMs = 0.0;
  double workerSetupAvgMs = 0.0;
  double workerRenderFrameAvgMs = 0.0;
  double workerBuildPreviewAvgMs = 0.0;
  double workerFinalSnapshotAvgMs = 0.0;
  double workerDiagnosticsAvgMs = 0.0;
  double immediateRasterizeAvgMs = 0.0;
  double immediateRasterizeMaxMs = 0.0;
  double cachedRasterizeAvgMs = 0.0;
  double cachedRasterizeMaxMs = 0.0;
  int immediateTileCount = 0;
  int cachedTileCount = 0;
  std::uint64_t fastPathFrames = 0;
  std::uint64_t slowPathFramesWithDirty = 0;
  std::uint64_t noDirtyFrames = 0;
  int steadyFrames = 0;
  // Bitmap payload sizes (rough proxy for per-frame GL upload bytes).
  // GL upload throughput on Apple silicon is ~10 GB/s for
  // GL_RGBA8 glTexSubImage2D, so a 3x 892x512 RGBA upload costs
  // ~0.55 ms of GPU bandwidth - useful to compare against CPU cost.
  std::size_t compositedUploadBytesPerFrame = 0;
  std::size_t flatUploadBytesPerFrame = 0;
  // Retained overlay payload bytes. The immediate overlay path keeps this at zero.
  std::size_t overlayUploadBytesPerFrame = 0;
  std::size_t steadyCompositedUploadBytesPerFrame = 0;
};

std::size_t CompositedPreviewPayloadBytes(const RenderResult::CompositedPreview& preview) {
  std::size_t totalBytes = 0;
  for (const auto& tile : preview.tiles) {
    totalBytes += static_cast<std::size_t>(tile.bitmap.dimensions.x) *
                  static_cast<std::size_t>(tile.bitmap.dimensions.y) * 4u;
    if (tile.textureSnapshot != nullptr) {
      const Vector2i dimensions = tile.textureSnapshot->dimensions();
      totalBytes +=
          static_cast<std::size_t>(dimensions.x) * static_cast<std::size_t>(dimensions.y) * 4u;
    }
  }
  return totalBytes;
}

FaithfulFrameDragStats RunFaithfulEditorFrameDragHarness(AsyncSVGDocument& asyncDoc,
                                                         svg::Renderer& renderer,
                                                         Entity targetEntity,
                                                         svg::SVGElement target,
                                                         int steadyFrames = 20) {
  using Clock = std::chrono::steady_clock;
  const auto elapsedMs = [](Clock::time_point start) {
    return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
  };

  RenderWorker renderWorker;

  const auto waitForResult = [&]() -> std::optional<RenderResult> {
    return WaitForRenderResult(renderWorker);
  };

  const auto postRequest = [&](uint64_t version, bool hasSelection, bool hasDrag) {
    RenderRequest request(renderer, asyncDoc.document());
    request.version = version;
    request.documentGeneration = asyncDoc.documentGeneration();
    request.structuralRemap = asyncDoc.consumePendingStructuralRemap();
    if (hasSelection) {
      request.selectedEntity = targetEntity;
    }
    if (hasDrag) {
      request.dragPreview = RenderRequest::DragPreview{
          .entity = targetEntity,
          .interactionKind = svg::compositor::InteractionHint::ActiveDrag,
      };
    }
    renderWorker.requestRender(request);
  };

  const auto captureOverlay = [&]() {
    // Matches `RenderCoordinator::rasterizeOverlayForCurrentSelection`:
    // capture a race-free selection chrome snapshot. Presentation draws
    // the snapshot immediately, so there is no retained overlay texture
    // or upload payload in the current editor path.
    ZoneScopedN("Harness::captureOverlay");
    const Transform2d canvasFromDoc = asyncDoc.document().canvasFromDocumentTransform();
    std::array<svg::SVGElement, 1> selection{target};
    return OverlayRenderer::captureChromeSnapshot(std::span<const svg::SVGElement>(selection),
                                                  std::nullopt, canvasFromDoc);
  };

  FaithfulFrameDragStats stats;
  double overlayTotal = 0.0;
  double workerTotal = 0.0;
  double workerSetupTotal = 0.0;
  double workerRenderFrameTotal = 0.0;
  double workerBuildPreviewTotal = 0.0;
  double workerFinalSnapshotTotal = 0.0;
  double workerDiagnosticsTotal = 0.0;
  double immediateRasterizeTotal = 0.0;
  double cachedRasterizeTotal = 0.0;

  // Phase 0 - page-load cold render.
  {
    const auto t = Clock::now();
    postRequest(1, false, false);
    auto result = waitForResult();
    stats.coldRenderMs = elapsedMs(t);
    EXPECT_TRUE(result.has_value());
    // Cold frame doesn't rasterize overlay (no selection yet) - matches
    // `RenderCoordinator` behavior where `selectionDiffers` would fire
    // only once the user clicks.
  }

  // Phase 1 - click-then-drag, one frame. Measures:
  //   (a) async render worker time
  //   (b) main-thread overlay capture
  //   (c) combined click → first-pixel-with-overlay wall-clock
  {
    SetGraphicsElementTranslation(target, Vector2d(4.0, 0.0));
    const auto tTotal = Clock::now();

    const auto tWorker = Clock::now();
    postRequest(2, true, true);
    auto result = waitForResult();
    EXPECT_TRUE(result.has_value());
    const double workerMs = result.has_value() ? result->workerMs : elapsedMs(tWorker);
    const auto clickRenderStats = renderWorker.compositorRenderFrameStats();

    const auto tOverlay = Clock::now();
    const SelectionChromeSnapshot overlaySnapshot = captureOverlay();
    const double overlayMs = elapsedMs(tOverlay);

    stats.clickToFirstPixelMs = elapsedMs(tTotal);
    stats.workerMaxMs = std::max(stats.workerMaxMs, workerMs);
    stats.overlayMaxMs = std::max(stats.overlayMaxMs, overlayMs);
    stats.immediateRasterizeMaxMs =
        std::max(stats.immediateRasterizeMaxMs, clickRenderStats.immediateRasterizeMs);
    stats.cachedRasterizeMaxMs =
        std::max(stats.cachedRasterizeMaxMs, clickRenderStats.cachedRasterizeMs);
    stats.immediateTileCount = clickRenderStats.immediateTileCount;
    stats.cachedTileCount = clickRenderStats.cachedTileCount;

    // Record upload byte counts (first frame is representative of
    // steady-state sizes since canvas dims don't change).
    if (result.has_value()) {
      if (result->compositedPreview.has_value()) {
        // M2C: composited preview is now a paint-order tile list, not
        // a flattened bg/promoted/fg triple. Total upload bytes is the
        // sum over all tiles' RGBA8 buffers.
        stats.compositedUploadBytesPerFrame =
            CompositedPreviewPayloadBytes(*result->compositedPreview);
      }
      stats.flatUploadBytesPerFrame = static_cast<std::size_t>(result->bitmap.dimensions.x) *
                                      static_cast<std::size_t>(result->bitmap.dimensions.y) * 4u;
    }
    EXPECT_FALSE(overlaySnapshot.paths.empty());
    stats.overlayUploadBytesPerFrame = 0u;
  }

  // Phase 2 - steady-state drag frames. Each frame does the same
  // worker round-trip + overlay capture the editor does.
  double steadyTotal = 0.0;
  for (int i = 0; i < steadyFrames; ++i) {
    SetGraphicsElementTranslation(target, Vector2d(static_cast<double>(i + 2) * 4.0, 0.0));
    const auto tTotal = Clock::now();

    const auto tWorker = Clock::now();
    postRequest(static_cast<uint64_t>(3 + i), true, true);
    auto result = waitForResult();
    EXPECT_TRUE(result.has_value());
    const double workerMs = result.has_value() ? result->workerMs : elapsedMs(tWorker);
    const auto renderStats = renderWorker.compositorRenderFrameStats();

    const auto tOverlay = Clock::now();
    (void)captureOverlay();
    const double overlayMs = elapsedMs(tOverlay);

    const double frameMs = elapsedMs(tTotal);
    steadyTotal += frameMs;
    overlayTotal += overlayMs;
    workerTotal += workerMs;
    if (result.has_value()) {
      workerSetupTotal += result->workerTiming.setupMs;
      workerRenderFrameTotal += result->workerTiming.renderFrameMs;
      workerBuildPreviewTotal += result->workerTiming.buildPreviewMs;
      workerFinalSnapshotTotal += result->workerTiming.finalSnapshotMs;
      workerDiagnosticsTotal += result->workerTiming.diagnosticsMs;
      if (result->compositedPreview.has_value()) {
        stats.steadyCompositedUploadBytesPerFrame =
            CompositedPreviewPayloadBytes(*result->compositedPreview);
      }
    }
    immediateRasterizeTotal += renderStats.immediateRasterizeMs;
    cachedRasterizeTotal += renderStats.cachedRasterizeMs;
    stats.steadyMaxMs = std::max(stats.steadyMaxMs, frameMs);
    stats.overlayMaxMs = std::max(stats.overlayMaxMs, overlayMs);
    stats.workerMaxMs = std::max(stats.workerMaxMs, workerMs);
    stats.immediateRasterizeMaxMs =
        std::max(stats.immediateRasterizeMaxMs, renderStats.immediateRasterizeMs);
    stats.cachedRasterizeMaxMs =
        std::max(stats.cachedRasterizeMaxMs, renderStats.cachedRasterizeMs);
    stats.immediateTileCount = renderStats.immediateTileCount;
    stats.cachedTileCount = renderStats.cachedTileCount;
  }
  stats.steadyFrames = steadyFrames;
  stats.steadyAvgMs = steadyTotal / steadyFrames;
  stats.overlayAvgMs = overlayTotal / steadyFrames;
  stats.workerAvgMs = workerTotal / steadyFrames;
  stats.workerSetupAvgMs = workerSetupTotal / steadyFrames;
  stats.workerRenderFrameAvgMs = workerRenderFrameTotal / steadyFrames;
  stats.workerBuildPreviewAvgMs = workerBuildPreviewTotal / steadyFrames;
  stats.workerFinalSnapshotAvgMs = workerFinalSnapshotTotal / steadyFrames;
  stats.workerDiagnosticsAvgMs = workerDiagnosticsTotal / steadyFrames;
  stats.immediateRasterizeAvgMs = immediateRasterizeTotal / steadyFrames;
  stats.cachedRasterizeAvgMs = cachedRasterizeTotal / steadyFrames;
  const auto fastPathCounters = renderWorker.compositorFastPathCountersForTesting();
  stats.fastPathFrames = fastPathCounters.fastPathFrames;
  stats.slowPathFramesWithDirty = fastPathCounters.slowPathFramesWithDirty;
  stats.noDirtyFrames = fastPathCounters.noDirtyFrames;

  return stats;
}

// Reproduces the editor's full click-drag round-trip against a splash-
// shape document, measuring wall-clock per simulated frame end-to-end
// (UI-thread push + worker render + result poll). This is the harness
// that gates the drag-start freeze, steady-state smoothness, and
// drag-end lag as shipped - not just the compositor's renderFrame
// component.
// Baseline latency budgets for a click-then-drag on the splash-shape
// document. The user's aspirational requirements are:
//   - Click → first pixel with moved shape: < 100 ms.
//   - Subsequent drag frames: < 8 ms (120 Hz fluid dragging).
//
// Observed floors on GitHub's shared macOS runners are worse than dev
// hardware: click-to-first-pixel lands ~365-490 ms on a quiet runner,
// but a busy runner has been seen at ~1167 ms. Budgets widened to
// ~3x the quiet-runner upper bound to absorb that variance while
// still catching real regressions; the aspirational targets live in
// comments above and get tightened when the editor-side bg/fg-split
// refactor lands.
constexpr double kClickToFirstPixelBudgetMs = 1500.0;
constexpr double kDragFrameBudgetMs = 40.0;

TEST(RenderWorkerE2ETest, ClickThenDragOnSplashShapeMeetsLatencyBudget) {
  if (!kRenderWorkerWallclockTestsEnabled) {
    GTEST_SKIP() << "Runner-speed-sensitive wall-clock budget test runs in the manual perf "
                    "target //donner/editor/tests:render_worker_wallclock_tests.";
  }

  // Read the ACTUAL `donner_splash.svg` (112 paths, complex filter
  // groups with real geometry - not a simplified stub). This is the
  // document the user is interacting with in the editor; test numbers
  // must match editor reality.
  const donner::tests::RequiredRunfile splashFile =
      donner::tests::ReadRequiredRunfile("donner_splash.svg");
  DONNER_REQUIRE_RUNFILE(splashFile);
  const std::string& splashSource = splashFile.contents;
  ASSERT_FALSE(splashSource.empty());

  AsyncSVGDocument asyncDoc;
  ASSERT_TRUE(asyncDoc.loadFromString(splashSource));
  asyncDoc.document().setCanvasSize(892, 512);

  // Drag a letter from the Donner group - the user's reported flow.
  auto target = asyncDoc.document().querySelector("#Donner path");
  ASSERT_TRUE(target.has_value()) << "splash lacks #Donner path - has file structure changed?";
  const Entity targetEntity = target->entity();

  svg::Renderer renderer;
  const auto stats = RunEditorFlowDragHarness(asyncDoc, renderer, targetEntity, *target, 20);

  std::cerr << "[PERF] ClickThenDragOnRealSplash: cold=" << stats.coldRenderMs
            << " ms, click->firstPixel=" << stats.clickToFirstPixelMs
            << " ms, steadyAvg=" << stats.steadyAvgMs << " ms, steadyMax=" << stats.steadyMaxMs
            << " ms\n";

  // The critical assertion: click → first rendered frame with the
  // moved shape must complete within the user's latency budget. When
  // this fails, the user sees a multi-second freeze between their
  // click and any visual feedback.
  EXPECT_LT(stats.clickToFirstPixelMs, kClickToFirstPixelBudgetMs)
      << "click-to-first-pixel latency blown - user will see a multi-second freeze after "
         "clicking-to-drag on the splash. The first-promote path is rebuilding state that "
         "should have been warmed by the cold render.";

  EXPECT_LT(stats.steadyAvgMs, kDragFrameBudgetMs)
      << "steady-state drag frames exceed the 120Hz budget - drag will feel laggy";
  EXPECT_LT(stats.steadyMaxMs, kDragFrameBudgetMs * 3)
      << "a steady-state drag frame spiked past 3x the 120Hz budget";

  // Golden validation: after the drag frames, the compositor-rendered output must match a fresh
  // non-composited full-document render of the same DOM state.
  SetGraphicsElementTranslation(*target, Vector2d(50.0, 0.0));
  svg::Renderer compositedRenderer;
  svg::Renderer referenceRenderer;
  {
    svg::DocumentWriteAccess access = asyncDoc.document().writeAccess();
    svg::compositor::CompositorController compositor(asyncDoc.document(), compositedRenderer);
    ASSERT_TRUE(compositor.promoteEntity(targetEntity));
    compositor.renderFrame(
        svg::RenderViewport{.size = Vector2d(892, 512), .devicePixelRatio = 1.0});
    referenceRenderer.draw(asyncDoc.document());
  }
  const auto compositedBitmap = compositedRenderer.takeSnapshot();
  const auto referenceBitmap = referenceRenderer.takeSnapshot();
  ASSERT_FALSE(compositedBitmap.empty()) << "composited render produced empty bitmap";
  ASSERT_FALSE(referenceBitmap.empty()) << "reference render produced empty bitmap";
  EXPECT_THAT(compositedBitmap.dimensions, testing::Eq(Vector2i(892, 512)));
  EXPECT_THAT(referenceBitmap.dimensions, testing::Eq(Vector2i(892, 512)));
  tests::CompareBitmapToBitmap(compositedBitmap, referenceBitmap, "splash_click_then_drag",
                               tests::ApprovedPixelToleranceParams(0.025f, 0, true));
}

TEST(RenderWorkerE2ETest, EndToEndDragHarnessOnSplashShape) {
  if (!kRenderWorkerWallclockTestsEnabled) {
    GTEST_SKIP() << "Runner-speed-sensitive wall-clock budget test runs in the manual perf "
                    "target //donner/editor/tests:render_worker_wallclock_tests.";
  }

  AsyncSVGDocument asyncDoc;
  ASSERT_TRUE(asyncDoc.loadFromString(R"svg(
<?xml version="1.0" encoding="UTF-8"?>
<svg xmlns="http://www.w3.org/2000/svg" width="892" height="512" viewBox="0 0 892 512">
  <defs>
    <filter id="blur-a"><feGaussianBlur in="SourceGraphic" stdDeviation="4.5"/></filter>
    <filter id="blur-b"><feGaussianBlur in="SourceGraphic" stdDeviation="6"/></filter>
    <filter id="blur-c"><feGaussianBlur in="SourceGraphic" stdDeviation="8"/></filter>
  </defs>
  <g class="wrapper">
    <rect width="892" height="512" fill="#0d0f1d"/>
    <g id="glow_behind" filter="url(#blur-a)">
      <rect x="170" y="390" width="80" height="80" fill="yellow" fill-opacity="0.5"/>
    </g>
    <rect id="letter_2" x="350" y="345" width="70" height="90" fill="red"/>
    <g id="glow_middle" filter="url(#blur-b)">
      <rect x="435" y="380" width="80" height="80" fill="yellow" fill-opacity="0.5"/>
    </g>
    <g id="glow_foreground" filter="url(#blur-c)">
      <rect x="670" y="370" width="80" height="80" fill="yellow" fill-opacity="0.5"/>
    </g>
  </g>
</svg>
  )svg"));
  asyncDoc.document().setCanvasSize(892, 512);

  auto target = asyncDoc.document().querySelector("#letter_2");
  ASSERT_TRUE(target.has_value());
  const Entity targetEntity = target->entity();

  svg::Renderer renderer;
  const auto stats = RunEditorFlowDragHarness(asyncDoc, renderer, targetEntity, *target, 10);

  std::cerr << "[PERF] EndToEndDragHarnessOnSplashShape: cold=" << stats.coldRenderMs
            << " ms, click->firstPixel=" << stats.clickToFirstPixelMs
            << " ms, steadyAvg=" << stats.steadyAvgMs << " ms, steadyMax=" << stats.steadyMaxMs
            << " ms\n";

  EXPECT_LT(stats.clickToFirstPixelMs, kClickToFirstPixelBudgetMs)
      << "click-to-first-pixel on splash-shape blown - see ClickThenDragOnSplashShapeMeets"
         "LatencyBudget for the primary assertion";
  EXPECT_LT(stats.steadyAvgMs, kDragFrameBudgetMs)
      << "steady-state drag blown - see ClickThenDrag test for primary assertion";
}

// Real-splash variant: reads `donner_splash.svg` from runfiles (BUILD
// data dep) and drives the same end-to-end harness. This is the test
// whose numbers should match the editor's observed behavior on the same
// document.
TEST(RenderWorkerE2ETest, EndToEndDragHarnessOnRealSplash) {
  if (!kRenderWorkerWallclockTestsEnabled) {
    GTEST_SKIP() << "Runner-speed-sensitive wall-clock budget test runs in the manual perf "
                    "target //donner/editor/tests:render_worker_wallclock_tests.";
  }

  const donner::tests::RequiredRunfile splashFile =
      donner::tests::ReadRequiredRunfile("donner_splash.svg");
  DONNER_REQUIRE_RUNFILE(splashFile);
  const std::string& splashSource = splashFile.contents;
  ASSERT_FALSE(splashSource.empty());

  AsyncSVGDocument asyncDoc;
  ASSERT_TRUE(asyncDoc.loadFromString(splashSource));
  asyncDoc.document().setCanvasSize(892, 512);

  auto target = asyncDoc.document().querySelector("#Donner path");
  ASSERT_TRUE(target.has_value()) << "splash lacks #Donner path";
  const Entity targetEntity = target->entity();

  svg::Renderer renderer;
  const auto stats = RunEditorFlowDragHarness(asyncDoc, renderer, targetEntity, *target, 10);

  std::cerr << "[PERF] EndToEndDragHarnessOnRealSplash (TinySkia): cold=" << stats.coldRenderMs
            << " ms, click->firstPixel=" << stats.clickToFirstPixelMs
            << " ms, steadyAvg=" << stats.steadyAvgMs << " ms, steadyMax=" << stats.steadyMaxMs
            << " ms\n";

  // Critical assertion on the real splash: click-to-first-pixel must
  // meet the user latency budget. This is the test that directly
  // reproduces the 4-second freeze the user reports.
  EXPECT_LT(stats.clickToFirstPixelMs, kClickToFirstPixelBudgetMs)
      << "click-to-first-pixel on real splash blown - this is the 4-second freeze the user "
         "sees when they click-to-drag a letter. The compositor is rebuilding state on the "
         "click's render that should have been warmed by the cold page-load render.";
  EXPECT_LT(stats.steadyAvgMs, kDragFrameBudgetMs)
      << "steady-state drag on real splash regressed past 20 ms/frame - drag will feel laggy";
}

// Faithful-frame drag harness on the real splash. Includes the
// synchronous overlay-chrome rasterize that the editor runs on the
// main thread every drag frame - this is the variable the
// `EndToEndDragHarness*` tests above *don't* measure, which explains
// why they report ~1.5ms/frame while the user observes 80ms/frame in
// the real editor.
//
// This test is a diagnostic: it prints the per-component breakdown
// (worker vs overlay vs GL-upload-proxy bytes) so we can attribute
// the observed 80ms to the right bucket. It asserts the TOTAL frame
// budget (16ms for 60Hz, aspirational 8ms for 120Hz) because that's
// what the user feels - but with a current-reality gate so the test
// reports the number without hiding regressions.
TEST(RenderWorkerE2ETest, FaithfulFrameDragOnRealSplashBreaksDownPerFrameCost) {
  if (!kRenderWorkerWallclockTestsEnabled) {
    GTEST_SKIP() << "Runner-speed-sensitive wall-clock budget test runs in the manual perf "
                    "target //donner/editor/tests:render_worker_wallclock_tests.";
  }

  const donner::tests::RequiredRunfile splashFile =
      donner::tests::ReadRequiredRunfile("donner_splash.svg");
  DONNER_REQUIRE_RUNFILE(splashFile);
  const std::string& splashSource = splashFile.contents;
  ASSERT_FALSE(splashSource.empty());

  AsyncSVGDocument asyncDoc;
  ASSERT_TRUE(asyncDoc.loadFromString(splashSource));
  asyncDoc.document().setCanvasSize(892, 512);

  auto target = asyncDoc.document().querySelector("#Donner path");
  ASSERT_TRUE(target.has_value()) << "splash lacks #Donner path";
  const Entity targetEntity = target->entity();

  svg::Renderer renderer;
  const auto stats =
      RunFaithfulEditorFrameDragHarness(asyncDoc, renderer, targetEntity, *target, 20);

  std::cerr << "[PERF] FaithfulFrameDragOnRealSplash:\n"
            << "  cold=" << stats.coldRenderMs << " ms\n"
            << "  click->firstPixel (incl. first overlay)=" << stats.clickToFirstPixelMs << " ms\n"
            << "  steady: avg=" << stats.steadyAvgMs << " ms, max=" << stats.steadyMaxMs
            << " ms over " << stats.steadyFrames << " frames\n"
            << "  worker (compositor renderFrame): avg=" << stats.workerAvgMs
            << " ms, max=" << stats.workerMaxMs << " ms\n"
            << "  worker split: setup=" << stats.workerSetupAvgMs
            << " ms, renderFrame=" << stats.workerRenderFrameAvgMs
            << " ms, buildPreview=" << stats.workerBuildPreviewAvgMs
            << " ms, finalSnapshot=" << stats.workerFinalSnapshotAvgMs
            << " ms, diagnostics=" << stats.workerDiagnosticsAvgMs << " ms\n"
            << "  immediate rasterize: avg=" << stats.immediateRasterizeAvgMs
            << " ms, max=" << stats.immediateRasterizeMaxMs
            << " ms, tiles=" << stats.immediateTileCount << "\n"
            << "  cached rasterize: avg=" << stats.cachedRasterizeAvgMs
            << " ms, max=" << stats.cachedRasterizeMaxMs << " ms, tiles=" << stats.cachedTileCount
            << "\n"
            << "  fast-path counters: fast=" << stats.fastPathFrames
            << ", slowDirty=" << stats.slowPathFramesWithDirty
            << ", noDirty=" << stats.noDirtyFrames << "\n"
            << "  overlay capture (main-thread): avg=" << stats.overlayAvgMs
            << " ms, max=" << stats.overlayMaxMs << " ms\n"
            << "  composited upload bytes/frame: " << stats.compositedUploadBytesPerFrame << " (~"
            << (stats.compositedUploadBytesPerFrame / (1024.0 * 1024.0)) << " MB)\n"
            << "  steady composited upload bytes/frame: "
            << stats.steadyCompositedUploadBytesPerFrame << " (~"
            << (stats.steadyCompositedUploadBytesPerFrame / (1024.0 * 1024.0)) << " MB)\n"
            << "  flat upload bytes/frame: " << stats.flatUploadBytesPerFrame << " (~"
            << (stats.flatUploadBytesPerFrame / (1024.0 * 1024.0)) << " MB)\n"
            << "  retained overlay bytes/frame: " << stats.overlayUploadBytesPerFrame << " (~"
            << (stats.overlayUploadBytesPerFrame / (1024.0 * 1024.0)) << " MB)\n";

  // The user observes 80 ms per drag frame in the real editor. If this
  // faithful harness reports <20 ms while the editor shows 80 ms, the
  // bulk of the cost is outside this measurement - almost certainly
  // the GL upload path or ImGui frame submission. The diagnostic
  // output above discriminates: if overlay+worker ~= 80 ms, the
  // culprit is CPU and visible here; if it's ~2 ms, the 80 ms lives
  // in the uncovered GL/present path and we need a headless-GL test.
  //
  // Budget gates against a CI-runner-shape floor rather than the 60 Hz
  // aspirational 16 ms - GitHub's shared macOS runners reliably land
  // the faithful breakdown around 39 ms/frame. 75 ms = ~2x observed,
  // still tight enough to catch real regressions (e.g. N+1 per-segment
  // traversal would be multi-hundred ms on real splash). Breakdown
  // lines above tell you WHERE the regression lives.
  EXPECT_LT(stats.steadyAvgMs, 75.0)
      << "faithful per-frame drag cost exceeded 75 ms on a real splash drag. Breakdown above "
         "tells you WHICH component grew - worker (compositor) vs overlay capture.";
}

TEST(RenderWorkerE2ETest, FaithfulFrameDragOnRealSplashBlueCenterBurstBreaksDownPerFrameCost) {
  if (!kRenderWorkerWallclockTestsEnabled) {
    GTEST_SKIP() << "Runner-speed-sensitive wall-clock budget test runs in the manual perf "
                    "target //donner/editor/tests:render_worker_wallclock_tests.";
  }

  const donner::tests::RequiredRunfile splashFile =
      donner::tests::ReadRequiredRunfile("donner_splash.svg");
  DONNER_REQUIRE_RUNFILE(splashFile);
  const std::string& splashSource = splashFile.contents;
  ASSERT_FALSE(splashSource.empty());

  AsyncSVGDocument asyncDoc;
  ASSERT_TRUE(asyncDoc.loadFromString(splashSource));
  asyncDoc.document().setCanvasSize(1784, 1024);

  auto target = asyncDoc.document().querySelector("#Blue_center_burst ellipse");
  ASSERT_TRUE(target.has_value()) << "splash lacks #Blue_center_burst ellipse";
  const Entity targetEntity = target->entity();

  svg::Renderer renderer;
  const auto stats =
      RunFaithfulEditorFrameDragHarness(asyncDoc, renderer, targetEntity, *target, 20);

  std::cerr << "[PERF] FaithfulFrameDragOnRealSplashBlueCenterBurst:\n"
            << "  cold=" << stats.coldRenderMs << " ms\n"
            << "  click->firstPixel (incl. first overlay)=" << stats.clickToFirstPixelMs << " ms\n"
            << "  steady: avg=" << stats.steadyAvgMs << " ms, max=" << stats.steadyMaxMs
            << " ms over " << stats.steadyFrames << " frames\n"
            << "  worker (compositor renderFrame): avg=" << stats.workerAvgMs
            << " ms, max=" << stats.workerMaxMs << " ms\n"
            << "  worker split: setup=" << stats.workerSetupAvgMs
            << " ms, renderFrame=" << stats.workerRenderFrameAvgMs
            << " ms, buildPreview=" << stats.workerBuildPreviewAvgMs
            << " ms, finalSnapshot=" << stats.workerFinalSnapshotAvgMs
            << " ms, diagnostics=" << stats.workerDiagnosticsAvgMs << " ms\n"
            << "  immediate rasterize: avg=" << stats.immediateRasterizeAvgMs
            << " ms, max=" << stats.immediateRasterizeMaxMs
            << " ms, tiles=" << stats.immediateTileCount << "\n"
            << "  cached rasterize: avg=" << stats.cachedRasterizeAvgMs
            << " ms, max=" << stats.cachedRasterizeMaxMs << " ms, tiles=" << stats.cachedTileCount
            << "\n"
            << "  fast-path counters: fast=" << stats.fastPathFrames
            << ", slowDirty=" << stats.slowPathFramesWithDirty
            << ", noDirty=" << stats.noDirtyFrames << "\n"
            << "  overlay capture (main-thread): avg=" << stats.overlayAvgMs
            << " ms, max=" << stats.overlayMaxMs << " ms\n"
            << "  composited upload bytes/frame: " << stats.compositedUploadBytesPerFrame << " (~"
            << (stats.compositedUploadBytesPerFrame / (1024.0 * 1024.0)) << " MB)\n"
            << "  steady composited upload bytes/frame: "
            << stats.steadyCompositedUploadBytesPerFrame << " (~"
            << (stats.steadyCompositedUploadBytesPerFrame / (1024.0 * 1024.0)) << " MB)\n"
            << "  flat upload bytes/frame: " << stats.flatUploadBytesPerFrame << " (~"
            << (stats.flatUploadBytesPerFrame / (1024.0 * 1024.0)) << " MB)\n"
            << "  retained overlay bytes/frame: " << stats.overlayUploadBytesPerFrame << " (~"
            << (stats.overlayUploadBytesPerFrame / (1024.0 * 1024.0)) << " MB)\n";

  EXPECT_LT(stats.steadyAvgMs, 75.0)
      << "faithful burst drag cost exceeded current CI-runner budget; breakdown above tells you "
         "whether the regression is worker, overlay, or upload volume.";
}

TEST(RenderWorkerE2ETest, RawSelectedZoomRenderOnRealSplashBreaksDownPerFrameCost) {
  if (!kRenderWorkerWallclockTestsEnabled) {
    GTEST_SKIP() << "Runner-speed-sensitive wall-clock budget test runs in the manual perf "
                    "target //donner/editor/tests:render_worker_wallclock_tests.";
  }

  const donner::tests::RequiredRunfile splashFile =
      donner::tests::ReadRequiredRunfile("donner_splash.svg");
  DONNER_REQUIRE_RUNFILE(splashFile);
  const std::string& splashSource = splashFile.contents;
  ASSERT_FALSE(splashSource.empty());

  AsyncSVGDocument asyncDoc;
  ASSERT_TRUE(asyncDoc.loadFromString(splashSource));

  ViewportState viewport;
  viewport.paneSize = Vector2d(892.0, 512.0);
  viewport.documentViewBox = Box2d::FromXYWH(0.0, 0.0, 892.0, 512.0);
  viewport.devicePixelRatio = 2.0;
  viewport.zoom = 6.0;
  viewport.panDocPoint = Vector2d(435.0, 350.0);
  viewport.panScreenPoint = Vector2d(446.0, 256.0);
  asyncDoc.document().setCanvasSize(viewport.rasterViewport().semanticCanvasSizePx.x,
                                    viewport.rasterViewport().semanticCanvasSizePx.y);

  auto target = asyncDoc.document().querySelector("#Donner_N_1");
  ASSERT_TRUE(target.has_value()) << "splash lacks #Donner_N_1";
  const Entity targetEntity = target->entity();

  svg::Renderer renderer;
  RenderWorker renderWorker;

  using Clock = std::chrono::steady_clock;
  const auto elapsedMs = [](Clock::time_point start) {
    return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
  };
  const auto waitForResult = [&]() -> std::optional<RenderResult> {
    return WaitForRenderResult(renderWorker);
  };
  const auto postSelectionPrewarm = [&](std::uint64_t version,
                                        const EditorRasterViewport& rasterViewport) {
    RenderRequest request(renderer, asyncDoc.document());
    request.version = version;
    request.documentGeneration = asyncDoc.documentGeneration();
    request.rasterViewport = rasterViewport;
    request.selectedEntity = targetEntity;
    request.dragPreview = RenderRequest::DragPreview{
        .entity = targetEntity,
        .interactionKind = svg::compositor::InteractionHint::Selection,
    };
    renderWorker.requestRender(request);
  };

  // Time the initial selection prewarm render on the exact same document in
  // this process as a runner-speed calibration baseline.
  double prewarmMs = 0.0;
  {
    const EditorRasterViewport rasterViewport = viewport.rasterViewport();
    const auto tPrewarm = Clock::now();
    postSelectionPrewarm(/*version=*/1, rasterViewport);
    ASSERT_TRUE(waitForResult().has_value());
    prewarmMs = elapsedMs(tPrewarm);
  }
  ASSERT_GT(prewarmMs, 0.0);

  double totalMs = 0.0;
  double maxMs = 0.0;
  double workerTotalMs = 0.0;
  double renderFrameTotalMs = 0.0;
  double buildPreviewTotalMs = 0.0;
  double diagnosticsTotalMs = 0.0;
  double immediateTotalMs = 0.0;
  double cachedTotalMs = 0.0;
  double mainComposeTotalMs = 0.0;
  int mainComposeCount = 0;
  std::size_t payloadBytes = 0;
  int immediateTiles = 0;
  int cachedTiles = 0;
  int maxImmediateTiles = 0;
  int maxCachedTiles = 0;
  int maxTotalTiles = 0;
  constexpr int kZoomFrames = 16;
  for (int i = 0; i < kZoomFrames; ++i) {
    const double zoom = 6.0 + static_cast<double>(i + 1) * 0.65;
    viewport.zoomAround(zoom, viewport.paneCenter());
    const EditorRasterViewport rasterViewport = viewport.rasterViewport();
    asyncDoc.document().setCanvasSize(rasterViewport.semanticCanvasSizePx.x,
                                      rasterViewport.semanticCanvasSizePx.y);

    const auto tFrame = Clock::now();
    postSelectionPrewarm(static_cast<std::uint64_t>(2 + i), rasterViewport);
    const std::optional<RenderResult> result = waitForResult();
    ASSERT_TRUE(result.has_value()) << "zoom frame " << i << " did not land";
    const double frameMs = elapsedMs(tFrame);
    totalMs += frameMs;
    maxMs = std::max(maxMs, frameMs);
    workerTotalMs += result->workerMs;
    renderFrameTotalMs += result->workerTiming.renderFrameMs;
    buildPreviewTotalMs += result->workerTiming.buildPreviewMs;
    diagnosticsTotalMs += result->workerTiming.diagnosticsMs;
    const auto renderStats = renderWorker.compositorRenderFrameStats();
    immediateTotalMs += renderStats.immediateRasterizeMs;
    cachedTotalMs += renderStats.cachedRasterizeMs;
    mainComposeTotalMs += renderStats.mainComposeMs;
    mainComposeCount += renderStats.mainComposeCount;
    immediateTiles = renderStats.immediateTileCount;
    cachedTiles = renderStats.cachedTileCount;
    maxImmediateTiles = std::max(maxImmediateTiles, renderStats.immediateTileCount);
    maxCachedTiles = std::max(maxCachedTiles, renderStats.cachedTileCount);
    maxTotalTiles =
        std::max(maxTotalTiles, renderStats.immediateTileCount + renderStats.cachedTileCount);
    if (result->compositedPreview.has_value()) {
      payloadBytes = CompositedPreviewPayloadBytes(*result->compositedPreview);
    }
  }

  const double avgZoomFrameMs = totalMs / kZoomFrames;
  const double avgToPrewarmRatio = avgZoomFrameMs / prewarmMs;

  std::cerr << "[PERF] RawSelectedZoomRenderOnRealSplash:\n"
            << "  prewarm=" << prewarmMs << " ms, avg=" << avgZoomFrameMs << " ms, max=" << maxMs
            << " ms, avg/prewarm=" << avgToPrewarmRatio << "x over " << kZoomFrames << " frames\n"
            << "  worker avg=" << (workerTotalMs / kZoomFrames)
            << " ms, renderFrame avg=" << (renderFrameTotalMs / kZoomFrames)
            << " ms, buildPreview avg=" << (buildPreviewTotalMs / kZoomFrames)
            << " ms, diagnostics avg=" << (diagnosticsTotalMs / kZoomFrames) << " ms\n"
            << "  immediate rasterize avg=" << (immediateTotalMs / kZoomFrames)
            << " ms, cached rasterize avg=" << (cachedTotalMs / kZoomFrames)
            << " ms, immediate tiles=" << immediateTiles << " (max=" << maxImmediateTiles
            << "), cached tiles=" << cachedTiles << " (max=" << maxCachedTiles
            << "), max total tiles=" << maxTotalTiles << "\n"
            << "  main compose avg=" << (mainComposeTotalMs / kZoomFrames)
            << " ms, passes=" << mainComposeCount << "\n"
            << "  payload bytes/frame=" << payloadBytes << " (~"
            << (payloadBytes / (1024.0 * 1024.0)) << " MB)\n";

  // Runner-speed-invariant structural work-count checks: every zoom frame
  // landed above, total rasterized tiles (up to kMaxCompositorLayers promoted
  // layers plus kMaxCompositorLayers + 1 interleaved static segments) stayed
  // within the compositor structural cap, and main-compose ran at most once
  // per zoom frame.
  constexpr int kMaxTotalCompositorTiles = 2 * svg::compositor::kMaxCompositorLayers + 1;
  EXPECT_GT(maxTotalTiles, 0) << "expected zoom frames to rasterize compositor tiles";
  EXPECT_LE(maxTotalTiles, kMaxTotalCompositorTiles)
      << "tile count per zoom frame exploded past compositor layer + static-segment cap";
  EXPECT_LE(mainComposeCount, kZoomFrames) << "main-compose ran more than once per zoom frame";

  // Recorded hosted macOS runs measured 484-1013 ms per zoom frame across 17
  // runs, so a raw 1000 ms wall-clock threshold sat inside normal runner-speed
  // noise. Gate instead on:
  //   1. An in-process calibration ratio against the same-document prewarm
  //      render (`prewarmMs`), which scales with host CPU speed and catches
  //      per-zoom-frame algorithmic regressions regardless of runner tier.
  //   2. A 1500 ms catastrophic sanity ceiling (~48% margin above the recorded
  //      1013 ms hosted max) to catch runaway full-pipeline regressions even if
  //      prewarm also slowed down.
  const double calibratedAvgBudgetMs = std::max(prewarmMs * 2.5, 500.0);
  EXPECT_LT(avgZoomFrameMs, calibratedAvgBudgetMs)
      << "raw selected zoom render average (" << avgZoomFrameMs
      << " ms) exceeded calibrated budget (" << calibratedAvgBudgetMs
      << " ms, prewarm=" << prewarmMs << " ms, ratio=" << avgToPrewarmRatio
      << "x); breakdown above tells whether the regression is immediate raster, cached raster, or "
         "preview diagnostics.";
  EXPECT_LT(avgZoomFrameMs, 1500.0)
      << "raw selected zoom render exploded beyond the 1500 ms catastrophic sanity ceiling "
         "(~48% margin above the 1013 ms recorded hosted max); breakdown above tells whether the "
         "regression is immediate raster, cached raster, or preview diagnostics.";
}

// Repros the user-observed multi-second compositor renderFrame on
// `donner_splash.svg` when the editor does a full click-drag-release
// cycle on one shape (the "D") followed by a click-drag on a different
// shape (the "O"). The existing single-shape harness above showed
// ~345 ms max per click-drag frame; the live editor reported ~3 s.
// Two candidate amplifiers are exercised here:
//   - **HiDPI-scaled canvas** - the live editor runs at device-pixel
//     ratio 2 on a Retina display, which roughly doubles the canvas
//     dimensions `donner_splash.svg` is rasterized into. Segment /
//     layer bitmaps scale 2x×2x = 4x in pixel count, so any O(N) pixel
//     work (segment rasterize, bg/fg compose, layer rasterize) grows
//     accordingly.
//   - **Second-promotion state churn** - when the user releases the D
//     and clicks the O, the drag target changes mid-session. The
//     compositor must demote the previous drag layer, promote a new
//     one, and reshuffle the segment set. Any cache miss there
//     rasterizes the whole splash twice over.
//
// The test asserts the per-click-drag compositor renderFrame stays
// under 500 ms. If it trips the threshold, run the editor against the
// same SVG and inspect the CompositorDebugPanel - the paint-order tile
// list, raster-time column, and state header (active hints, split
// path, last promote-refusal reason) give the equivalent breakdown
// live.
TEST(RenderWorkerE2ETest, MultiShapeClickDragHiDpiRepro) {
  if (!kRenderWorkerWallclockTestsEnabled) {
    GTEST_SKIP() << "Runner-speed-sensitive wall-clock budget test runs in the manual perf "
                    "target //donner/editor/tests:render_worker_wallclock_tests.";
  }

  const donner::tests::RequiredRunfile splashFile =
      donner::tests::ReadRequiredRunfile("donner_splash.svg");
  DONNER_REQUIRE_RUNFILE(splashFile);
  const std::string& splashSource = splashFile.contents;
  ASSERT_FALSE(splashSource.empty());

  AsyncSVGDocument asyncDoc;
  ASSERT_TRUE(asyncDoc.loadFromString(splashSource));
  // Simulates the editor at 2x devicePixelRatio on a Retina display:
  // `RenderCoordinator::maybeRequestRender` pushes `desiredCanvasSize`
  // through to `SVGDocument::setCanvasSize`, which multiplies by dpr.
  // 1784×1024 = 2× the splash's natural 892×512 design size.
  asyncDoc.document().setCanvasSize(1784, 1024);

  auto donnerPath = asyncDoc.document().querySelector("#Donner path");
  ASSERT_TRUE(donnerPath.has_value())
      << "splash lacks #Donner path - did the fixture structure change?";
  const Entity donnerEntity = donnerPath->entity();

  svg::Renderer renderer;
  RenderWorker renderWorker;

  using Clock = std::chrono::steady_clock;
  const auto elapsedMs = [](Clock::time_point start) {
    return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
  };
  const auto waitForResult = [&]() -> std::optional<RenderResult> {
    return WaitForRenderResult(renderWorker);
  };
  const auto post = [&](uint64_t version, Entity selectedEntity, Entity dragEntity) {
    RenderRequest request(renderer, asyncDoc.document());
    request.version = version;
    request.documentGeneration = asyncDoc.documentGeneration();
    request.structuralRemap = asyncDoc.consumePendingStructuralRemap();
    request.selectedEntity = selectedEntity;
    if (dragEntity != entt::null) {
      request.dragPreview = RenderRequest::DragPreview{
          .entity = dragEntity,
          .interactionKind = svg::compositor::InteractionHint::ActiveDrag,
      };
    }
    renderWorker.requestRender(request);
  };

  struct PhaseTiming {
    std::string label;
    double wallMs = 0.0;
  };
  std::vector<PhaseTiming> timings;

  const auto runPhase = [&](std::string_view label, Entity selected, Entity drag,
                            uint64_t version) {
    const auto t = Clock::now();
    post(version, selected, drag);
    auto result = waitForResult();
    const double ms = elapsedMs(t);
    EXPECT_TRUE(result.has_value()) << label;
    timings.push_back({std::string(label), ms});
  };

  // Phase 0: page-load cold render, no selection / drag. Matches the
  // editor's first frame after opening the file.
  runPhase("cold", entt::null, entt::null, 1);

  // Phase 1: click on "D" - first promote. `SelectTool` sets both
  // `selectedEntity` and `dragPreview(ActiveDrag)` on mouse-down.
  AsGraphicsElement(*donnerPath).setTransform(Transform2d::Translate(Vector2d(4.0, 0.0)));
  runPhase("click-D (first promote)", donnerEntity, donnerEntity, 2);

  // Phase 2: steady drag on "D" - a few mouse-move frames.
  for (int i = 0; i < 3; ++i) {
    AsGraphicsElement(*donnerPath)
        .setTransform(Transform2d::Translate(Vector2d(static_cast<double>(i + 2) * 8.0, 0.0)));
    runPhase("drag-D", donnerEntity, donnerEntity, static_cast<uint64_t>(3 + i));
  }

  // Phase 3: release. `SelectTool::onMouseUp` clears the drag preview;
  // the editor still carries the selection to keep the compositor
  // warm on the released layer.
  runPhase("release-D (selection kept)", donnerEntity, entt::null, 6);

  // Phase 4: click on a DIFFERENT shape. Use a second path from the
  // Donner group if available; otherwise any non-Donner path. This
  // forces the compositor to demote the previous drag layer and
  // promote a fresh one - the "click O blanks canvas" scenario.
  auto alternatePath = asyncDoc.document().querySelector("#Donner path:nth-of-type(2)");
  if (!alternatePath.has_value()) {
    alternatePath = asyncDoc.document().querySelector("svg > path");
  }
  ASSERT_TRUE(alternatePath.has_value()) << "no alternate path to click on";
  const Entity alternateEntity = alternatePath->entity();
  AsGraphicsElement(*alternatePath).setTransform(Transform2d::Translate(Vector2d(4.0, 0.0)));
  runPhase("click-O (second promote)", alternateEntity, alternateEntity, 7);

  // Phase 5: drag on O - matches the user's second drag gesture.
  for (int i = 0; i < 3; ++i) {
    AsGraphicsElement(*alternatePath)
        .setTransform(Transform2d::Translate(Vector2d(static_cast<double>(i + 2) * 8.0, 0.0)));
    runPhase("drag-O", alternateEntity, alternateEntity, static_cast<uint64_t>(8 + i));
  }

  std::cerr << "[PERF] MultiShapeClickDragHiDpiRepro (canvas 1784x1024):\n";
  for (const auto& t : timings) {
    std::cerr << "  " << t.label << ": " << t.wallMs << " ms\n";
  }

  // Click-drag frames (Phase 1 and Phase 4) exercise the first-promote
  // path on each shape. Before the `demoteEntity` fix, the SECOND
  // promote (click-O) cost ~3.7s because `demoteEntity` unconditionally
  // set `rootDirty_` and wiped every segment cache - forcing 8x
  // `rasterizeLayer` and all 9 segments to rebuild. After the fix the
  // drag-target swap reuses every cached layer / segment whose
  // boundary pair survived, so click-D and click-O both land around
  // the same "first promote on this shape" cost.
  //
  // Budget: 2500 ms. Dev hardware lands both clicks ~1.3 s at
  // 1784x1024; shared GitHub macOS runners land ~1.6-1.7 s with
  // occasional spikes to ~2.0 s under load, so 1500 ms flaked in CI
  // even though the code itself is behaving. 2500 ms stays tight
  // enough to catch the regression this test exists for (click-O at
  // ~3.7 s before the `demoteEntity` fix) while tolerating runner
  // shape. The `click-O < 2 × click-D` ratio assertion below is the
  // stricter regression gate and is unaffected by runner speed. A
  // follow-up optimization (incremental segment split around the new
  // layer) can pull both clicks into the 100-300 ms range the user
  // ultimately wants; when that lands, drop this budget accordingly.
  for (const auto& t : timings) {
    if (t.label == "click-D (first promote)" || t.label == "click-O (second promote)") {
      EXPECT_LT(t.wallMs, 2500.0)
          << t.label
          << " - the most common regression is re-introducing the eager "
             "`rootDirty_ = true` / segment-cache wipe in `CompositorController"
             "::demoteEntity`. Reproduce in the editor and open the layer "
             "inspector panel: a raster-time column where most segments and "
             "layers all rasterize on the click (instead of just the dragged "
             "entity's layer) indicates that regression.";
    }
  }

  // The most direct regression gate for the fix: the SECOND click
  // must not cost dramatically more than the FIRST click. Before the
  // fix click-O was ~3x click-D (3678 ms vs 1264 ms). After the fix
  // the two land within noise of each other because no cached layer
  // / segment is needlessly invalidated across the drag-target swap.
  double clickDMs = 0.0;
  double clickOMs = 0.0;
  for (const auto& t : timings) {
    if (t.label == "click-D (first promote)") {
      clickDMs = t.wallMs;
    }
    if (t.label == "click-O (second promote)") {
      clickOMs = t.wallMs;
    }
  }
  EXPECT_LT(clickOMs, clickDMs * 2.0)
      << "click-O (" << clickOMs << " ms) is more than 2x click-D (" << clickDMs
      << " ms). Drag-target swap should cost about the same as an initial "
         "promote - every order of magnitude over click-D is cache invalidation "
         "that the fix was meant to prevent.";
}

// Regression: clicking a different element mid-session (D → release → O) used
// to produce a one-frame transparent-canvas flash in the editor. Root cause was
// `CompositorController::composeLayers` calling `renderer_->beginFrame()` (which
// recreates the main renderer's pixmap as fully transparent) and then skipping
// the actual compose because `skipMainComposeDuringSplit_` was on. The main
// renderer's `takeSnapshot` then returned a transparent bitmap, which could
// seed a full-canvas composited tile whenever split tiles were not available.
//
// The fix preserves the main renderer's framebuffer across skip-compose frames.
// This test models the retained tile cache while polling each phase of the
// click-D → drag-D → release-D → click-O sequence. A fallback CPU snapshot must
// contain real pixels, while a split preview may omit that redundant full-frame
// copy only when its current tiles resolve to retained non-transparent pixels.
TEST(RenderWorkerE2ETest, PresentationStaysNonTransparentAcrossDragTargetSwap) {
  const donner::tests::RequiredRunfile splashFile =
      donner::tests::ReadRequiredRunfile("donner_splash.svg");
  DONNER_REQUIRE_RUNFILE(splashFile);
  const std::string& splashSource = splashFile.contents;
  ASSERT_FALSE(splashSource.empty());

  AsyncSVGDocument asyncDoc;
  ASSERT_TRUE(asyncDoc.loadFromString(splashSource));
  asyncDoc.document().setCanvasSize(892, 512);

  auto donnerPath = asyncDoc.document().querySelector("#Donner path");
  ASSERT_TRUE(donnerPath.has_value());
  const Entity donnerEntity = donnerPath->entity();

  svg::Renderer renderer;
  RenderWorker renderWorker;

  const auto waitForResult = [&]() -> std::optional<RenderResult> {
    return WaitForRenderResult(renderWorker);
  };
  const auto post = [&](uint64_t version, Entity selectedEntity, Entity dragEntity) {
    RenderRequest request(renderer, asyncDoc.document());
    request.captureCpuSnapshot = true;
    request.version = version;
    request.documentGeneration = asyncDoc.documentGeneration();
    request.structuralRemap = asyncDoc.consumePendingStructuralRemap();
    request.selectedEntity = selectedEntity;
    if (dragEntity != entt::null) {
      request.dragPreview = RenderRequest::DragPreview{
          .entity = dragEntity,
          .interactionKind = svg::compositor::InteractionHint::ActiveDrag,
      };
    }
    renderWorker.requestRender(request);
  };
  const auto isBitmapMostlyTransparent = [](const svg::RendererBitmap& bitmap) {
    if (bitmap.empty()) {
      return true;
    }
    // Count non-zero-alpha pixels. If ≥1% of pixels have any alpha, the
    // bitmap contains real content (the splash has a navy background
    // fill that covers the whole canvas, so at rest this is ~100%).
    const std::size_t pixelCount = static_cast<std::size_t>(bitmap.dimensions.x) *
                                   static_cast<std::size_t>(bitmap.dimensions.y);
    std::size_t nonTransparent = 0;
    for (std::size_t i = 0; i < pixelCount; ++i) {
      if (bitmap.pixels[i * 4u + 3u] != 0u) {
        ++nonTransparent;
      }
    }
    return nonTransparent * 100u < pixelCount;
  };

  // A tile carries its pixels in whichever form the backend presents: a CPU
  // bitmap on TinySkia, a GPU texture snapshot on Geode. The presenter retains
  // either form across metadata-only frames, so the model has to as well - and
  // the texture form is read back once so the transparency check below stays a
  // real pixel check on both backends.
  const auto tilePayloadPixels =
      [](const RenderResult::CompositedTile& tile) -> svg::RendererBitmap {
    if (!tile.bitmap.empty()) {
      return tile.bitmap;
    }
    if (tile.textureSnapshot != nullptr) {
      return tile.textureSnapshot->takeSnapshot();
    }
    return svg::RendererBitmap{};
  };

  std::unordered_map<std::string, svg::RendererBitmap> retainedTileBitmaps;
  auto checkResult = [&](std::string_view phase) {
    auto result = waitForResult();
    ASSERT_TRUE(result.has_value()) << "no result for " << phase;
    if (!result->bitmap.empty()) {
      EXPECT_FALSE(isBitmapMostlyTransparent(result->bitmap))
          << phase << ": fallback CPU snapshot is at least 99% transparent and would flash blank";
    }

    ASSERT_TRUE(result->compositedPreview.has_value()) << phase << ": no presentation payload";
    bool currentPresentationHasContent = false;
    for (const RenderResult::CompositedTile& tile : result->compositedPreview->tiles) {
      if (svg::RendererBitmap payload = tilePayloadPixels(tile); !payload.empty()) {
        retainedTileBitmaps[tile.id] = std::move(payload);
      }
      const auto retained = retainedTileBitmaps.find(tile.id);
      ASSERT_NE(retained, retainedTileBitmaps.end())
          << phase << ": metadata-only tile " << tile.id << " was never published with pixels";
      currentPresentationHasContent |= !isBitmapMostlyTransparent(retained->second);
    }
    EXPECT_TRUE(currentPresentationHasContent)
        << phase << ": current retained tile set is at least 99% transparent";
  };

  // Phase 0 - cold render. Flat must contain real document content.
  post(1, entt::null, entt::null);
  checkResult("cold");

  // Phase 1 - click-drag on D. Composited tiles replace the redundant full-frame copy.
  AsGraphicsElement(*donnerPath).setTransform(Transform2d::Translate(Vector2d(4.0, 0.0)));
  post(2, donnerEntity, donnerEntity);
  checkResult("click-D");

  // Phase 2 - drag frames. Metadata-only tiles must resolve to retained pixels.
  for (int i = 0; i < 3; ++i) {
    AsGraphicsElement(*donnerPath)
        .setTransform(Transform2d::Translate(Vector2d(static_cast<double>(i + 2) * 4.0, 0.0)));
    post(static_cast<uint64_t>(3 + i), donnerEntity, donnerEntity);
    checkResult("drag-D");
  }

  // Phase 3 - release D (selection kept).
  post(6, donnerEntity, entt::null);
  checkResult("release-D");

  // Phase 4 - click a different shape. THE critical phase: before the
  // fix, this was when the presenter fell back to flat and saw a
  // transparent texture.
  auto alternate = asyncDoc.document().querySelector("#Donner path:nth-of-type(2)");
  if (!alternate.has_value()) {
    alternate = asyncDoc.document().querySelector("svg > path");
  }
  ASSERT_TRUE(alternate.has_value());
  const Entity alternateEntity = alternate->entity();
  AsGraphicsElement(*alternate).setTransform(Transform2d::Translate(Vector2d(4.0, 0.0)));
  post(7, alternateEntity, alternateEntity);
  checkResult("click-O (drag-target swap)");
}

// Exercises the drag-end writeback → structural remap path end-to-end.
// Drags, then pushes a `ReplaceDocumentCommand` with the current source
// (with modified transform) as the writeback would. The compositor
// should route through `remapAfterStructuralReplace`, not
// `resetAllLayers(documentReplaced=true)`. Asserts the reset counter
// does NOT bump - if it did, the remap path regressed.
TEST(RenderWorkerE2ETest, DragEndWritebackTakesStructuralRemapPath) {
  const char* kSvgSource = R"svg(
<?xml version="1.0" encoding="UTF-8"?>
<svg xmlns="http://www.w3.org/2000/svg" width="400" height="200">
  <defs><filter id="blur"><feGaussianBlur in="SourceGraphic" stdDeviation="3"/></filter></defs>
  <rect width="400" height="200" fill="white"/>
  <g id="glow" filter="url(#blur)"><circle cx="300" cy="100" r="30" fill="yellow"/></g>
  <rect id="target" x="50" y="50" width="80" height="80" fill="red"/>
</svg>
  )svg";

  AsyncSVGDocument asyncDoc;
  ASSERT_TRUE(asyncDoc.loadFromString(kSvgSource));
  asyncDoc.document().setCanvasSize(400, 200);

  auto target = asyncDoc.document().querySelector("#target");
  ASSERT_TRUE(target.has_value());
  const Entity targetEntity = target->entity();

  svg::Renderer renderer;
  RenderWorker renderWorker;

  const auto waitForResult = [&]() -> std::optional<RenderResult> {
    return WaitForRenderResult(renderWorker);
  };

  const auto postRequest = [&](uint64_t version, bool drag) {
    RenderRequest request(renderer, asyncDoc.document());
    request.captureCpuSnapshot = true;
    request.version = version;
    request.documentGeneration = asyncDoc.documentGeneration();
    request.structuralRemap = asyncDoc.consumePendingStructuralRemap();
    request.selectedEntity = targetEntity;
    if (drag) {
      request.dragPreview = RenderRequest::DragPreview{
          .entity = targetEntity,
          .interactionKind = svg::compositor::InteractionHint::ActiveDrag,
      };
    }
    renderWorker.requestRender(request);
  };

  // Drive: prewarm + 3 drag frames.
  postRequest(1, false);
  ASSERT_TRUE(waitForResult().has_value());
  for (int i = 0; i < 3; ++i) {
    AsGraphicsElement(*target).setTransform(
        Transform2d::Translate(Vector2d(static_cast<double>(i + 1) * 4.0, 0.0)));
    postRequest(static_cast<uint64_t>(2 + i), true);
    ASSERT_TRUE(waitForResult().has_value());
  }

  // At this point the compositor should be fully warm. Reset counter
  // must still be zero.
  EXPECT_EQ(renderWorker.compositorResetCountForTesting(), 0u);

  // Simulate drag-end writeback: push a `ReplaceDocumentCommand` with
  // the same structural tree but updated transform attribute on
  // `#target` (the writeback patch would produce this).
  const std::string writebackSource = R"svg(
<?xml version="1.0" encoding="UTF-8"?>
<svg xmlns="http://www.w3.org/2000/svg" width="400" height="200">
  <defs><filter id="blur"><feGaussianBlur in="SourceGraphic" stdDeviation="3"/></filter></defs>
  <rect width="400" height="200" fill="white"/>
  <g id="glow" filter="url(#blur)"><circle cx="300" cy="100" r="30" fill="yellow"/></g>
  <rect id="target" x="50" y="50" width="80" height="80" fill="red" transform="translate(30,0)"/>
</svg>
  )svg";
  asyncDoc.applyMutation(
      EditorCommand::ReplaceDocumentCommand(writebackSource, /*preserveUndoOnReparse=*/true));
  asyncDoc.flushFrame();

  // `flushFrame` applied the ReplaceDocument via `setDocumentMaybeStructural`.
  // The remap should be sitting in pendingStructuralRemap_ for the next
  // render request to carry.

  // Refetch the target entity - entity ids changed across the reparse.
  auto targetAfterReplace = asyncDoc.document().querySelector("#target");
  ASSERT_TRUE(targetAfterReplace.has_value());

  // Post the next render request. The worker consumes the remap and
  // takes the structural-remap path instead of resetAllLayers.
  RenderRequest postReplaceRequest(renderer, asyncDoc.document());
  postReplaceRequest.captureCpuSnapshot = true;
  postReplaceRequest.version = 100;
  postReplaceRequest.documentGeneration = asyncDoc.documentGeneration();
  postReplaceRequest.structuralRemap = asyncDoc.consumePendingStructuralRemap();
  postReplaceRequest.selectedEntity = targetAfterReplace->entity();
  ASSERT_FALSE(postReplaceRequest.structuralRemap.empty())
      << "structural remap should be populated after preserve-undo ReplaceDocumentCommand";
  renderWorker.requestRender(postReplaceRequest);
  auto postReplaceResult = waitForResult();
  ASSERT_TRUE(postReplaceResult.has_value());

  const svg::RendererBitmap& postReplaceBitmap = postReplaceResult->bitmap;
  ASSERT_FALSE(postReplaceBitmap.empty()) << "post-replace CPU snapshot must refresh";
  const auto pixelAt = [&](int x, int y) -> std::array<uint8_t, 4> {
    const size_t offset =
        static_cast<size_t>(y) * postReplaceBitmap.rowBytes + static_cast<size_t>(x) * 4u;
    return {postReplaceBitmap.pixels[offset + 0u], postReplaceBitmap.pixels[offset + 1u],
            postReplaceBitmap.pixels[offset + 2u], postReplaceBitmap.pixels[offset + 3u]};
  };
  const auto movedOnlyPixel = pixelAt(150, 90);
  const auto originalOnlyPixel = pixelAt(60, 90);
  EXPECT_THAT(movedOnlyPixel, Rgba(Gt(200), ::testing::Lt(80), ::testing::Lt(80), ::testing::_))
      << "post-release CPU snapshot must show #target at its writeback transform";
  EXPECT_THAT(originalOnlyPixel, Rgba(Gt(200), Gt(200), Gt(200), ::testing::_))
      << "post-release CPU snapshot should have the white background at the old position";

  EXPECT_EQ(renderWorker.compositorResetCountForTesting(), 0u)
      << "drag-end writeback took the full-reset path instead of the structural remap path - "
         "Option B regressed";
}

TEST(RenderWorkerE2ETest, StructuralRemapSurvivesSupersededWritebackRequest) {
  const char* kSvgSource = R"svg(
<svg xmlns="http://www.w3.org/2000/svg" width="400" height="200">
  <defs><filter id="blur"><feGaussianBlur in="SourceGraphic" stdDeviation="3"/></filter></defs>
  <rect width="400" height="200" fill="white"/>
  <g id="glow" filter="url(#blur)"><circle cx="300" cy="100" r="30" fill="yellow"/></g>
  <rect id="target" x="50" y="50" width="80" height="80" fill="red"/>
</svg>
  )svg";
  const char* kSvgAfterWriteback = R"svg(
<svg xmlns="http://www.w3.org/2000/svg" width="400" height="200">
  <defs><filter id="blur"><feGaussianBlur in="SourceGraphic" stdDeviation="3"/></filter></defs>
  <rect width="400" height="200" fill="white"/>
  <g id="glow" filter="url(#blur)"><circle cx="300" cy="100" r="30" fill="yellow"/></g>
  <rect id="target" x="50" y="50" width="80" height="80" fill="red" transform="translate(30,0)"/>
</svg>
  )svg";

  AsyncSVGDocument asyncDoc;
  ASSERT_TRUE(asyncDoc.loadFromString(kSvgSource));
  asyncDoc.document().setCanvasSize(400, 200);

  auto target = asyncDoc.document().querySelector("#target");
  ASSERT_TRUE(target.has_value());

  svg::Renderer renderer;
  RenderWorker renderWorker;

  const auto waitForResult = [&]() -> std::optional<RenderResult> {
    return WaitForRenderResult(renderWorker);
  };
  const auto waitUntilIdle = [&]() -> bool {
    return PollUntil([&] { (void)renderWorker.pollResult(); },
                     [&] { return !renderWorker.isBusy(); });
  };

  RenderRequest initialRequest(renderer, asyncDoc.document());
  initialRequest.version = 1;
  initialRequest.documentGeneration = asyncDoc.documentGeneration();
  initialRequest.selectedEntity = target->entity();
  initialRequest.dragPreview = RenderRequest::DragPreview{
      .entity = target->entity(),
      .interactionKind = svg::compositor::InteractionHint::Selection,
  };
  renderWorker.requestRender(initialRequest);
  ASSERT_TRUE(waitForResult().has_value());
  ASSERT_EQ(renderWorker.compositorResetCountForTesting(), 0u);

  asyncDoc.applyMutation(
      EditorCommand::ReplaceDocumentCommand(kSvgAfterWriteback, /*preserveUndoOnReparse=*/true));
  ASSERT_TRUE(asyncDoc.flushFrame());
  auto targetAfterWriteback = asyncDoc.document().querySelector("#target");
  ASSERT_TRUE(targetAfterWriteback.has_value());

  RenderRequest supersededRequest(renderer, asyncDoc.document());
  supersededRequest.version = 2;
  supersededRequest.documentGeneration = asyncDoc.documentGeneration();
  supersededRequest.structuralRemap = asyncDoc.consumePendingStructuralRemap();
  ASSERT_FALSE(supersededRequest.structuralRemap.empty());
  // Simulate a writeback render request that got superseded before the worker
  // advanced its compositor to the replacement document generation. The remap
  // must remain available for the next real request.
  renderWorker.requestRender(supersededRequest);
  ASSERT_TRUE(waitUntilIdle());

  RenderRequest followupRequest(renderer, asyncDoc.document());
  followupRequest.version = 3;
  followupRequest.documentGeneration = asyncDoc.documentGeneration();
  followupRequest.selectedEntity = targetAfterWriteback->entity();
  followupRequest.dragPreview = RenderRequest::DragPreview{
      .entity = targetAfterWriteback->entity(),
      .interactionKind = svg::compositor::InteractionHint::ActiveDrag,
  };
  ASSERT_TRUE(followupRequest.structuralRemap.empty());
  renderWorker.requestRender(followupRequest);
  ASSERT_TRUE(waitForResult().has_value());

  EXPECT_EQ(renderWorker.compositorResetCountForTesting(), 0u)
      << "A superseded writeback request consumed the only structural remap, so the follow-up "
         "drag request reset every compositor layer.";
}

TEST(RenderWorkerE2ETest, StructuralWritebackDoesNotResizeCanvasAndRerasterFilterLayers) {
  const char* kSvgSource = R"svg(
<svg xmlns="http://www.w3.org/2000/svg" width="200" height="100">
  <defs><filter id="blur"><feGaussianBlur in="SourceGraphic" stdDeviation="3"/></filter></defs>
  <rect width="200" height="100" fill="white"/>
  <g id="glow" filter="url(#blur)"><circle cx="150" cy="50" r="20" fill="yellow"/></g>
  <rect id="target" x="20" y="20" width="40" height="40" fill="red"/>
</svg>
  )svg";
  const char* kSvgAfterWriteback = R"svg(
<svg xmlns="http://www.w3.org/2000/svg" width="200" height="100">
  <defs><filter id="blur"><feGaussianBlur in="SourceGraphic" stdDeviation="3"/></filter></defs>
  <rect width="200" height="100" fill="white"/>
  <g id="glow" filter="url(#blur)"><circle cx="150" cy="50" r="20" fill="yellow"/></g>
  <rect id="target" x="20" y="20" width="40" height="40" fill="red" transform="translate(10,0)"/>
</svg>
  )svg";

  AsyncSVGDocument asyncDoc;
  ASSERT_TRUE(asyncDoc.loadFromString(kSvgSource));
  const Vector2i editorCanvasSize(400, 200);
  asyncDoc.document().setCanvasSize(editorCanvasSize.x, editorCanvasSize.y);

  auto target = asyncDoc.document().querySelector("#target");
  auto glow = asyncDoc.document().querySelector("#glow");
  ASSERT_TRUE(target.has_value());
  ASSERT_TRUE(glow.has_value());

  svg::Renderer renderer;
  RenderWorker renderWorker;

  const auto waitForResult = [&]() -> std::optional<RenderResult> {
    return WaitForRenderResult(renderWorker);
  };
  const auto postRequest = [&](uint64_t version, Entity selectedEntity) {
    RenderRequest request(renderer, asyncDoc.document());
    request.version = version;
    request.documentGeneration = asyncDoc.documentGeneration();
    request.structuralRemap = asyncDoc.consumePendingStructuralRemap();
    request.selectedEntity = selectedEntity;
    if (selectedEntity != entt::null) {
      request.dragPreview = RenderRequest::DragPreview{
          .entity = selectedEntity,
          .interactionKind = svg::compositor::InteractionHint::Selection,
      };
    }
    renderWorker.requestRender(request);
  };
  const auto layerGeneration = [&](Entity entity) -> std::optional<uint64_t> {
    for (const auto& row : renderWorker.compositorLayerInspectorRows()) {
      if (row.entity == entity) {
        return row.generation;
      }
    }
    return std::nullopt;
  };

  postRequest(1, target->entity());
  ASSERT_TRUE(waitForResult().has_value());
  const auto glowGenerationBefore = layerGeneration(glow->entity());
  ASSERT_TRUE(glowGenerationBefore.has_value()) << "#glow should be a mandatory filter layer";

  asyncDoc.applyMutation(
      EditorCommand::ReplaceDocumentCommand(kSvgAfterWriteback, /*preserveUndoOnReparse=*/true));
  ASSERT_TRUE(asyncDoc.flushFrame());
  // Mirrors RenderCoordinator's canvas maintenance. Before the fix, the
  // structural reparse dropped back to 200x100 here, this branch called
  // setCanvasSize(400,200), and the compositor took the needsFullRebuild
  // path that rerasterized every preserved filter layer.
  if (asyncDoc.document().canvasSize() != editorCanvasSize) {
    asyncDoc.document().setCanvasSize(editorCanvasSize.x, editorCanvasSize.y);
  }

  auto targetAfterWriteback = asyncDoc.document().querySelector("#target");
  auto glowAfterWriteback = asyncDoc.document().querySelector("#glow");
  ASSERT_TRUE(targetAfterWriteback.has_value());
  ASSERT_TRUE(glowAfterWriteback.has_value());

  postRequest(2, targetAfterWriteback->entity());
  ASSERT_TRUE(waitForResult().has_value());

  EXPECT_EQ(renderWorker.compositorResetCountForTesting(), 0u);
  const auto glowGenerationAfter = layerGeneration(glowAfterWriteback->entity());
  ASSERT_TRUE(glowGenerationAfter.has_value());
  EXPECT_EQ(*glowGenerationAfter, *glowGenerationBefore)
      << "Unchanged mandatory filter layer rerasterized across structural writeback; "
         "the editor canvas size must be preserved before the remap reaches the worker.";
}

// Completes the Option B coverage matrix: a user-typed source-pane
// edit that produces a `ReplaceDocumentCommand` whose new tree is
// structurally equivalent to the old one (same tags, same ids) should
// ALSO take the structural-remap path, not `resetAllLayers`. Without
// it, a user tweaking a transform value by typing would pay the same
// multi-second reset cost the drag-end path used to pay.
//
// The distinction from `DragEndWritebackTakesStructuralRemapPath` is the command's origin: source
// pane fallback emits `preserveUndoOnReparse=false`, while self-writeback emits true. Undo metadata
// must not determine whether an equivalent tree preserves the compositor entity space.
TEST(RenderWorkerE2ETest, SourcePaneStructurallyEquivalentReparseAvoidsReset) {
  const char* kSvgOriginal = R"svg(
<svg xmlns="http://www.w3.org/2000/svg" width="400" height="200">
  <defs><filter id="blur"><feGaussianBlur in="SourceGraphic" stdDeviation="3"/></filter></defs>
  <rect width="400" height="200" fill="white"/>
  <g id="glow" filter="url(#blur)"><circle cx="300" cy="100" r="30" fill="yellow"/></g>
  <rect id="target" x="50" y="50" width="80" height="80" fill="red"/>
</svg>
  )svg";
  // Same structure; only the `fill` value on #target changed (red →
  // magenta). Structural-equivalence check should match.
  const char* kSvgStructurallyEquivalentEdit = R"svg(
<svg xmlns="http://www.w3.org/2000/svg" width="400" height="200">
  <defs><filter id="blur"><feGaussianBlur in="SourceGraphic" stdDeviation="3"/></filter></defs>
  <rect width="400" height="200" fill="white"/>
  <g id="glow" filter="url(#blur)"><circle cx="300" cy="100" r="30" fill="yellow"/></g>
  <rect id="target" x="50" y="50" width="80" height="80" fill="magenta"/>
</svg>
  )svg";

  AsyncSVGDocument asyncDoc;
  ASSERT_TRUE(asyncDoc.loadFromString(kSvgOriginal));
  asyncDoc.document().setCanvasSize(400, 200);

  auto target = asyncDoc.document().querySelector("#target");
  ASSERT_TRUE(target.has_value());
  const Entity targetEntity = target->entity();

  svg::Renderer renderer;
  RenderWorker renderWorker;

  const auto waitForResult = [&]() -> std::optional<RenderResult> {
    return WaitForRenderResult(renderWorker);
  };

  const auto postRequest = [&](uint64_t version, bool drag) {
    RenderRequest request(renderer, asyncDoc.document());
    request.version = version;
    request.documentGeneration = asyncDoc.documentGeneration();
    request.structuralRemap = asyncDoc.consumePendingStructuralRemap();
    request.selectedEntity = targetEntity;
    if (drag) {
      request.dragPreview = RenderRequest::DragPreview{
          .entity = targetEntity,
          .interactionKind = svg::compositor::InteractionHint::ActiveDrag,
      };
    }
    renderWorker.requestRender(request);
  };

  // Prewarm so the compositor has filter + segment caches.
  postRequest(1, false);
  ASSERT_TRUE(waitForResult().has_value());
  EXPECT_EQ(renderWorker.compositorResetCountForTesting(), 0u);

  // Force the source-pane fallback command rather than the targeted attribute classifier. The
  // parsed tree is equivalent, so it must still take the structural-remap path.
  asyncDoc.applyMutation(EditorCommand::ReplaceDocumentCommand(kSvgStructurallyEquivalentEdit,
                                                               /*preserveUndoOnReparse=*/false));
  asyncDoc.flushFrame();

  auto targetAfterEdit = asyncDoc.document().querySelector("#target");
  ASSERT_TRUE(targetAfterEdit.has_value());

  RenderRequest postEditRequest(renderer, asyncDoc.document());
  postEditRequest.version = 100;
  postEditRequest.documentGeneration = asyncDoc.documentGeneration();
  postEditRequest.structuralRemap = asyncDoc.consumePendingStructuralRemap();
  postEditRequest.selectedEntity = targetAfterEdit->entity();
  renderWorker.requestRender(postEditRequest);
  ASSERT_TRUE(waitForResult().has_value());

  const uint64_t resetCount = renderWorker.compositorResetCountForTesting();
  EXPECT_EQ(resetCount, 0u) << "source-pane structurally-equivalent edit took the reset path";
}

}  // namespace
}  // namespace donner::editor
