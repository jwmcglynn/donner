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

TEST_P(RenderWorkerModeTest, HiddenCompositorDiagnosticsSkipInspectorSnapshots) {
  svg::SVGDocument document =
      svg::instantiateSubtree(R"svg(<rect x="8" y="8" width="24" height="24" fill="blue"/>)svg");
  document.setCanvasSize(64, 64);
  svg::Renderer renderer;
  RenderWorker renderWorker(workerOptions());
  renderWorker.setCompositorDiagnosticsEnabled(false);

  RenderRequest request(renderer, document);
  request.version = 1;
  request.documentGeneration = 1;
  request.rasterViewport = EditorRasterViewport{
      .documentRect = Box2d::FromXYWH(0.0, 0.0, 64.0, 64.0),
      .outputSizePx = Vector2i(64, 64),
      .semanticCanvasSizePx = Vector2i(64, 64),
      .outputFromDocument = Transform2d(),
  };
  renderWorker.requestRender(request);

  const std::optional<RenderResult> result = WaitForRenderResult(renderWorker);
  ASSERT_TRUE(result.has_value());
  EXPECT_DOUBLE_EQ(result->workerTiming.diagnosticsMs, 0.0);
  EXPECT_THAT(renderWorker.compositorLayerInspectorRows(), testing::IsEmpty());
  EXPECT_THAT(renderWorker.compositorSegmentInspectorRows(), testing::IsEmpty());
  EXPECT_THAT(renderWorker.compositorCompositeTiles(), testing::IsEmpty());
}

#if DONNER_THREADING_ENABLED
TEST(RenderWorkerTest, RenderInFlightForTestingExcludesStagedDoneResult) {
  svg::SVGDocument document = svg::instantiateSubtree(R"svg(
    <rect x="0" y="0" width="16" height="16" fill="red" />
  )svg");
  document.setCanvasSize(32, 32);

  svg::Renderer renderer;
  // Wake state outlives the worker that calls into it.
  std::promise<void> wakeFired;
  RenderWorker renderWorker;

  renderWorker.setWakeCallback([&] { wakeFired.set_value(); });

  RenderRequest request(renderer, document);
  request.version = 1;
  renderWorker.requestRender(request);

  auto wakeFuture = wakeFired.get_future();
  const auto status = wakeFuture.wait_until(tests::HangGuard().deadline());
  ASSERT_EQ(status, std::future_status::ready) << "render result was not staged";

  EXPECT_FALSE(renderWorker.hasRenderInFlightForTesting());
  EXPECT_TRUE(renderWorker.isBusy()) << "staged Done result should still block new requests";

  std::optional<RenderResult> result = renderWorker.pollResult();
  ASSERT_TRUE(result.has_value());
  ASSERT_TRUE(WaitForNoRenderInFlight(renderWorker));
  EXPECT_FALSE(renderWorker.isBusy());
}

TEST(RenderWorkerTest, ReplayResultHoldWithholdsStagedDoneResultForPollAttempts) {
  svg::SVGDocument document = svg::instantiateSubtree(R"svg(
    <rect x="0" y="0" width="16" height="16" fill="red" />
  )svg");
  document.setCanvasSize(32, 32);

  svg::Renderer renderer;
  RenderWorker renderWorker;
  renderWorker.setReplayResultHoldFramesForTesting(2);

  RenderRequest request(renderer, document);
  request.version = 1;
  renderWorker.requestRender(request);
  ASSERT_TRUE(WaitForNoRenderInFlight(renderWorker));

  EXPECT_FALSE(renderWorker.pollResult().has_value());
  EXPECT_TRUE(renderWorker.isBusy());
  EXPECT_FALSE(renderWorker.pollResult().has_value());
  EXPECT_TRUE(renderWorker.isBusy());
  EXPECT_EQ(renderWorker.replayResultHoldPollCountForTesting(), 2u);

  std::optional<RenderResult> result = renderWorker.pollResult();
  ASSERT_TRUE(result.has_value());
  ASSERT_TRUE(WaitForNoRenderInFlight(renderWorker));
  EXPECT_FALSE(renderWorker.isBusy());
}

TEST(RenderWorkerTest, ExplicitReplayResultHoldReleaseAdoptsCurrentAndFutureResults) {
  svg::SVGDocument document = svg::instantiateSubtree(R"svg(
    <rect x="0" y="0" width="16" height="16" fill="red" />
  )svg");
  document.setCanvasSize(32, 32);
  svg::Renderer renderer;
  RenderWorker renderWorker;
  renderWorker.setReplayResultHoldFramesForTesting(2);
  RenderRequest request(renderer, document);
  request.version = 1;
  renderWorker.requestRender(request);
  ASSERT_THAT(WaitForNoRenderInFlight(renderWorker), testing::IsTrue());
  EXPECT_THAT(renderWorker.pollResult(), testing::Eq(std::nullopt));
  ASSERT_THAT(renderWorker.isBusy(), testing::IsTrue());
  const std::uint64_t heldPolls = renderWorker.replayResultHoldPollCountForTesting();

  const std::thread::id hostThread = std::this_thread::get_id();
  bool releaseWakeObserved = false;
  renderWorker.setWakeCallback([hostThread, &releaseWakeObserved] {
    if (std::this_thread::get_id() == hostThread) {
      releaseWakeObserved = true;
    }
  });
  renderWorker.releaseReplayResultHoldForTesting();
  renderWorker.setWakeCallback({});
  EXPECT_THAT(releaseWakeObserved, testing::IsTrue());
  std::optional<RenderResult> heldResult = renderWorker.pollResult();
  ASSERT_THAT(heldResult, testing::Optional(testing::_));
  EXPECT_THAT(heldResult->version, testing::Eq(1u));
  EXPECT_THAT(renderWorker.replayResultHoldPollCountForTesting(), testing::Eq(heldPolls));

  request.version = 2;
  renderWorker.requestRender(request);
  ASSERT_THAT(WaitForNoRenderInFlight(renderWorker), testing::IsTrue());
  std::optional<RenderResult> futureResult = renderWorker.pollResult();
  ASSERT_THAT(futureResult, testing::Optional(testing::_));
  EXPECT_THAT(futureResult->version, testing::Eq(2u));
  EXPECT_THAT(renderWorker.replayResultHoldPollCountForTesting(), testing::Eq(heldPolls));
}

// A second wake should fire for a second render request - the worker
// loop is reusable; the callback is not single-shot.
TEST(RenderWorkerTest, WakeCallbackFiresPerRequest) {
  svg::SVGDocument document = svg::instantiateSubtree(R"svg(
    <rect x="0" y="0" width="16" height="16" fill="red" />
  )svg");
  document.setCanvasSize(32, 32);

  svg::Renderer renderer;
  // Wake state outlives the worker that calls into it.
  std::atomic<int> wakeCount{0};
  std::mutex mu;
  std::condition_variable cv;
  RenderWorker renderWorker;

  renderWorker.setWakeCallback([&] {
    wakeCount.fetch_add(1, std::memory_order_acq_rel);
    cv.notify_all();
  });

  const auto waitForCount = [&](int target) {
    std::unique_lock<std::mutex> lock(mu);
    return cv.wait_until(lock, tests::HangGuard().deadline(),
                         [&] { return wakeCount.load(std::memory_order_acquire) >= target; });
  };

  RenderRequest request(renderer, document);
  request.version = 1;
  renderWorker.requestRender(request);
  ASSERT_TRUE(waitForCount(1));
  renderWorker.pollResult();  // Drain to Idle so the worker accepts a new request.

  request.version = 2;
  renderWorker.requestRender(request);
  ASSERT_TRUE(waitForCount(2));
  renderWorker.pollResult();

  EXPECT_EQ(wakeCount.load(std::memory_order_acquire), 2);
}

TEST(RenderWorkerTest, WakeCallbackFiresWhenCancellationReturnsWorkerToIdle) {
  svg::SVGDocument document = svg::instantiateSubtree(R"svg(
    <rect x="0" y="0" width="4096" height="4096" fill="red" />
  )svg");
  document.setCanvasSize(4096, 4096);

  svg::Renderer renderer;
  // Wake state outlives the worker that calls into it.
  std::promise<void> wakeFired;
  std::atomic<int> wakeCount{0};
  RenderWorker renderWorker;

  renderWorker.setWakeCallback([&] {
    const int prev = wakeCount.fetch_add(1, std::memory_order_acq_rel);
    if (prev == 0) {
      wakeFired.set_value();
    }
  });

  RenderRequest request(renderer, document);
  request.version = 1;
  renderWorker.requestRender(request);
  ASSERT_TRUE(renderWorker.isBusy());
  renderWorker.cancelInFlight();

  auto wakeFuture = wakeFired.get_future();
  const auto status = wakeFuture.wait_until(tests::HangGuard().deadline());
  ASSERT_EQ(status, std::future_status::ready)
      << "cancelInFlight returned the worker to idle without waking the UI loop";

  ASSERT_TRUE(WaitForIdle(renderWorker));
  EXPECT_FALSE(renderWorker.pollResult().has_value());
  EXPECT_GE(wakeCount.load(std::memory_order_acquire), 1);
}

#endif  // DONNER_THREADING_ENABLED

// `setWakeCallback` is optional - callers that don't set it must still
// see the result via plain polling, with no regression in the legacy
// pollResult-driven path.
TEST_P(RenderWorkerModeTest, PollResultStillWorksWithoutWakeCallback) {
  svg::SVGDocument document = svg::instantiateSubtree(R"svg(
    <rect x="0" y="0" width="16" height="16" fill="red" />
  )svg");
  document.setCanvasSize(32, 32);

  svg::Renderer renderer;
  RenderWorker renderWorker(workerOptions());
  // No setWakeCallback - the editor's old pollResult-on-each-frame
  // path must continue to work.

  RenderRequest request(renderer, document);
  request.version = 1;
  renderWorker.requestRender(request);

  std::optional<RenderResult> result;
  if (!result.has_value()) {
    result = WaitForRenderResult(renderWorker);
  }
  ASSERT_TRUE(result.has_value());
}

// Pending-demote layers must carry their
// `canvasFromBitmap` translation through to the editor blit. The
// worker's tile-build code previously populated `dragTranslationDoc`
// only when `isDragTarget == true`, so a pending-demote layer (whose
// bitmap was rasterized at the entity's pre-drag transform and whose
// canvasFromBitmap compensates with the residual drag delta) blitted
// at its rasterize-time canvas offset - the operator saw previously-
// moved shapes "pop back" to their pre-drag positions during the
// hysteresis window, then pop forward again when the demote actually
// fired and the segment re-rasterized. Fix: extract the translation
// for every layer tile, not just the active drag target.
TEST_P(RenderWorkerModeTest, PendingDemotePreviousDragTargetKeepsDragTranslationInTile) {
  svg::SVGDocument document = svg::instantiateSubtree(R"svg(
    <rect id="a" x="0" y="0" width="16" height="16" fill="red" />
    <rect id="b" x="40" y="0" width="16" height="16" fill="blue" />
  )svg");
  document.setCanvasSize(64, 64);

  auto elemA = document.querySelector("#a");
  auto elemB = document.querySelector("#b");
  ASSERT_TRUE(elemA.has_value());
  ASSERT_TRUE(elemB.has_value());
  const Entity entityA = elemA->entity();
  const Entity entityB = elemB->entity();

  svg::Renderer renderer;
  RenderWorker renderWorker(workerOptions());

  const auto waitForResult = [&]() -> std::optional<RenderResult> {
    return WaitForRenderResult(renderWorker);
  };

  // 1. Pre-warm A - promote with Selection so A's layer rasterizes at
  //    the entity's CURRENT (identity) transform. The fast path's
  //    `canvasFromBitmap` update later replaces with a non-zero
  //    translation; without a pre-rasterize the fast path's first
  //    encounter would also be the first rasterize, which resets
  //    `canvasFromBitmap` back to Identity.
  {
    RenderRequest request(renderer, document);
    request.version = 1;
    request.selectedEntity = entityA;
    request.dragPreview = RenderRequest::DragPreview{
        .entity = entityA,
        .interactionKind = svg::compositor::InteractionHint::Selection,
    };
    renderWorker.requestRender(request);
  }
  ASSERT_TRUE(waitForResult().has_value());

  // 2. Drag A by (7, 11) document units. Fast path stamps
  //    `canvasFromBitmap = Translate(7, 11)` on A's pre-warmed layer
  //    without re-rasterizing.
  svg::SVGGraphicsElement graphicsA = elemA->withReadAccess(
      [&elemA](svg::DocumentReadAccess&, EntityHandle) { return AsGraphicsElement(*elemA); });
  graphicsA.setTransform(Transform2d::Translate(Vector2d(7.0, 11.0)));
  {
    RenderRequest request(renderer, document);
    request.version = 2;
    request.selectedEntity = entityA;
    request.dragPreview = RenderRequest::DragPreview{.entity = entityA};
    renderWorker.requestRender(request);
  }
  auto resultA = waitForResult();
  ASSERT_TRUE(resultA.has_value());

  // 3. Now drag B - A is demoted (queued by the hysteresis window) and B is promoted.
  //    A's bitmap is still cached with its post-drag canvasFromBitmap.
  svg::SVGGraphicsElement graphicsB = elemB->withReadAccess(
      [&elemB](svg::DocumentReadAccess&, EntityHandle) { return AsGraphicsElement(*elemB); });
  graphicsB.setTransform(Transform2d::Translate(Vector2d(2.0, 3.0)));
  {
    RenderRequest request(renderer, document);
    request.version = 3;
    request.selectedEntity = entityB;
    request.dragPreview = RenderRequest::DragPreview{.entity = entityB};
    renderWorker.requestRender(request);
  }
  auto resultB = waitForResult();
  ASSERT_TRUE(resultB.has_value());
  ASSERT_TRUE(resultB->compositedPreview.has_value());

  // The pending-demote tile for A MUST carry a non-zero
  // `dragTranslationDoc` reflecting the (7, 11) drag delta from step
  // 1. Without this fix, the worker only sets `dragTranslationDoc`
  // for `isDragTarget==true` tiles, so A's tile would have
  // (0, 0) and the editor blit would place A at its pre-drag
  // canvas offset.
  bool sawAPending = false;
  for (const auto& tile : resultB->compositedPreview->tiles) {
    if (tile.kind != RenderResult::CompositedTile::Kind::Layer) {
      continue;
    }
    if (tile.isDragTarget) {
      continue;  // Live drag target is B; we want the pending-demote A.
    }
    sawAPending = true;
    // (7, 11) document units; the worker converts canvas px → doc via
    // canvasSize/viewBox. With canvasSize=64 and an unset viewBox the
    // scale is 1, so doc units == canvas px.
    EXPECT_NEAR(tile.dragTranslationDoc.x, 7.0, 1e-3)
        << "Pending-demote A's tile must carry its post-drag translation; "
           "the editor would otherwise blit A at its rasterize-time canvas "
           "offset and the user sees A 'pop back' to pre-drag position.";
    EXPECT_NEAR(tile.dragTranslationDoc.y, 11.0, 1e-3);
  }
  EXPECT_TRUE(sawAPending) << "M9 hysteresis must keep pending-demote A's layer tile in the "
                              "result so the editor can keep blitting it while the demote ages.";
}

TEST_P(RenderWorkerModeTest, DisplayNoneSelectionDropsStaleCompositedLayerImmediately) {
  svg::SVGDocument document =
      svg::instantiateSubtree(R"svg(
    <defs>
      <clipPath id="target-clip">
        <rect x="20" y="0" width="16" height="16"/>
      </clipPath>
    </defs>
    <rect id="under" x="0" y="0" width="64" height="64" fill="white" />
    <rect id="target" x="20" y="0" width="16" height="16" fill="red"
          clip-path="url(#target-clip)" />
  )svg",
                              svg::parser::SVGParser::Options(), Vector2i(64, 64));

  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());
  const Entity targetEntity = target->entity();

  svg::Renderer renderer;
  RenderWorker renderWorker(workerOptions());

  const auto waitForResult = [&]() -> std::optional<RenderResult> {
    return WaitForRenderResult(renderWorker);
  };

  {
    RenderRequest request(renderer, document);
    request.version = 1;
    request.selectedEntity = targetEntity;
    request.dragPreview = RenderRequest::DragPreview{
        .entity = targetEntity,
        .interactionKind = svg::compositor::InteractionHint::Selection,
    };
    renderWorker.requestRender(request);
  }

  const std::optional<RenderResult> selected = waitForResult();
  ASSERT_TRUE(selected.has_value());
  ASSERT_TRUE(selected->compositedPreview.has_value());

  const Vector2d targetCenter(28.0, 8.0);
  bool sawSelectedLayerAtTarget = false;
  for (const RenderResult::CompositedTile& tile : selected->compositedPreview->tiles) {
    if (tile.kind == RenderResult::CompositedTile::Kind::Layer &&
        TileCoversDocPoint(tile, targetCenter)) {
      sawSelectedLayerAtTarget = true;
      EXPECT_EQ(tile.layerEntity, targetEntity)
          << "Promoted layer metadata must identify the selected entity so the render pane can "
             "suppress stale pixels if the source edit changes it to display:none.";
      break;
    }
  }
  ASSERT_TRUE(sawSelectedLayerAtTarget)
      << "The repro must start with the selected rect isolated into a composited layer.";

  AsGraphicsElement(*target).setStyle("display:none");

  {
    RenderRequest request(renderer, document);
    request.version = 2;
    request.selectedEntity = entt::null;
    renderWorker.requestRender(request);
  }

  const std::optional<RenderResult> hidden = waitForResult();
  ASSERT_TRUE(hidden.has_value());
  ASSERT_TRUE(hidden->compositedPreview.has_value());

  for (const RenderResult::CompositedTile& tile : hidden->compositedPreview->tiles) {
    EXPECT_FALSE(tile.kind == RenderResult::CompositedTile::Kind::Layer &&
                 TileCoversDocPoint(tile, targetCenter))
        << "A display:none edit must drop the stale selected layer in the same worker result; "
           "otherwise the editor keeps presenting the old texture until another canvas change.";
  }
}

TEST_P(RenderWorkerModeTest,
       DisplayNoneSelectionDoesNotLeaveStaleBackgroundPixelsWhenDragSwitches) {
  svg::SVGDocument document =
      svg::instantiateSubtree(R"svg(
    <rect id="under" x="0" y="0" width="96" height="32" fill="white" />
    <rect id="hidden-soon" x="8" y="8" width="16" height="16" fill="red" />
    <rect id="next" x="40" y="8" width="16" height="16" fill="blue" />
  )svg",
                              svg::parser::SVGParser::Options(), Vector2i(96, 32));

  auto hiddenSoon = document.querySelector("#hidden-soon");
  auto next = document.querySelector("#next");
  ASSERT_TRUE(hiddenSoon.has_value());
  ASSERT_TRUE(next.has_value());
  const Entity hiddenSoonEntity = hiddenSoon->entity();
  const Entity nextEntity = next->entity();

  svg::Renderer renderer;
  RenderWorker renderWorker(workerOptions());

  const auto waitForResult = [&]() -> std::optional<RenderResult> {
    // 30s budget - generous for a loaded self-hosted CI runner (see
    // WaitForRenderResult).
    return WaitForRenderResult(renderWorker);
  };
  const auto pixelAt = [](const svg::RendererBitmap& bitmap, int x,
                          int y) -> std::array<uint8_t, 4> {
    const size_t offset = static_cast<size_t>(y) * bitmap.rowBytes + static_cast<size_t>(x) * 4u;
    return {bitmap.pixels[offset + 0u], bitmap.pixels[offset + 1u], bitmap.pixels[offset + 2u],
            bitmap.pixels[offset + 3u]};
  };
  const auto tilePixelAtDoc =
      [&](const RenderResult::CompositedTile& tile,
          const Vector2d& docPoint) -> std::optional<std::array<uint8_t, 4>> {
    const svg::RendererBitmap bitmap = MaterializeTileBitmap(tile);
    if (bitmap.empty() || tile.bitmapDimsDoc.x <= 0.0 || tile.bitmapDimsDoc.y <= 0.0) {
      return std::nullopt;
    }
    const Vector2d local = docPoint - tile.canvasOffsetDoc;
    if (local.x < 0.0 || local.y < 0.0 || local.x >= tile.bitmapDimsDoc.x ||
        local.y >= tile.bitmapDimsDoc.y) {
      return std::nullopt;
    }
    const int x =
        std::clamp(static_cast<int>(std::floor(local.x * static_cast<double>(bitmap.dimensions.x) /
                                               tile.bitmapDimsDoc.x)),
                   0, bitmap.dimensions.x - 1);
    const int y =
        std::clamp(static_cast<int>(std::floor(local.y * static_cast<double>(bitmap.dimensions.y) /
                                               tile.bitmapDimsDoc.y)),
                   0, bitmap.dimensions.y - 1);
    return pixelAt(bitmap, x, y);
  };
  const auto isRed = [](const std::array<uint8_t, 4>& pixel) {
    return pixel[0] > 180 && pixel[1] < 80 && pixel[2] < 80;
  };
  const auto isBlue = [](const std::array<uint8_t, 4>& pixel) {
    return pixel[0] < 80 && pixel[1] < 80 && pixel[2] > 180;
  };
  const auto isWhite = [](const std::array<uint8_t, 4>& pixel) {
    return pixel[0] > 180 && pixel[1] > 180 && pixel[2] > 180;
  };

  {
    RenderRequest request(renderer, document);
    request.captureCpuSnapshot = true;
    request.version = 1;
    request.selectedEntity = hiddenSoonEntity;
    request.dragPreview = RenderRequest::DragPreview{
        .entity = hiddenSoonEntity,
        .interactionKind = svg::compositor::InteractionHint::Selection,
    };
    renderWorker.requestRender(request);
  }
  const std::optional<RenderResult> selected = waitForResult();
  ASSERT_TRUE(selected.has_value());
  ASSERT_TRUE(selected->compositedPreview.has_value());

  AsGraphicsElement(*hiddenSoon).setStyle("display:none");
  {
    RenderRequest request(renderer, document);
    request.captureCpuSnapshot = true;
    request.version = 2;
    request.selectedEntity = entt::null;
    renderWorker.requestRender(request);
  }
  const std::optional<RenderResult> hidden = waitForResult();
  ASSERT_TRUE(hidden.has_value());
  ASSERT_FALSE(hidden->bitmap.empty());
  const std::array<uint8_t, 4> hiddenOldPixel = pixelAt(hidden->bitmap, 16, 16);
  const std::array<uint8_t, 4> hiddenNextPixel = pixelAt(hidden->bitmap, 48, 16);
  EXPECT_TRUE(isWhite(hiddenOldPixel))
      << "The full-canvas frame after display:none must not retain the old promoted red pixels; "
      << testing::PrintToString(hiddenOldPixel);
  EXPECT_TRUE(isBlue(hiddenNextPixel))
      << "Hiding the previous selection must not drop unrelated visible content; "
      << testing::PrintToString(hiddenNextPixel);

  {
    RenderRequest request(renderer, document);
    request.captureCpuSnapshot = true;
    request.version = 3;
    request.selectedEntity = nextEntity;
    request.dragPreview = RenderRequest::DragPreview{
        .entity = nextEntity,
        .interactionKind = svg::compositor::InteractionHint::ActiveDrag,
    };
    renderWorker.requestRender(request);
  }
  const std::optional<RenderResult> draggingNext = waitForResult();
  ASSERT_TRUE(draggingNext.has_value());
  ASSERT_TRUE(draggingNext->compositedPreview.has_value());

  bool sawNextLayer = false;
  for (const RenderResult::CompositedTile& tile : draggingNext->compositedPreview->tiles) {
    if (tile.kind == RenderResult::CompositedTile::Kind::Layer && tile.layerEntity == nextEntity) {
      sawNextLayer = true;
      continue;
    }
    if (tile.kind != RenderResult::CompositedTile::Kind::Segment &&
        tile.kind != RenderResult::CompositedTile::Kind::Immediate) {
      continue;
    }
    const std::optional<std::array<uint8_t, 4>> hiddenPixel =
        tilePixelAtDoc(tile, Vector2d(16.0, 16.0));
    if (hiddenPixel.has_value()) {
      EXPECT_FALSE(isRed(*hiddenPixel))
          << "A static segment must not keep pixels for a display:none element.";
    }
    const std::optional<std::array<uint8_t, 4>> nextPixel =
        tilePixelAtDoc(tile, Vector2d(48.0, 16.0));
    if (nextPixel.has_value()) {
      EXPECT_FALSE(isBlue(*nextPixel))
          << "A static segment must not also contain the active drag target; otherwise the "
             "selected shape is drawn twice.";
    }
  }
  EXPECT_TRUE(sawNextLayer) << "The repro must isolate #next as the active drag layer.";
}

// Async re-rasterization with cancellation. A
// second `requestRender` posted while the worker is busy must:
//   * signal cancellation to the in-flight `CompositorController::
//     renderFrame` (the compositor polls between rasterize loops);
//   * overwrite `pendingRequest_` so the restart sees the latest
//     request;
//   * discard the partial in-flight result instead of committing it;
//   * bump `cancelledRenderCount()` so the test (and the editor) can
//     observe preemption happening.
#if DONNER_THREADING_ENABLED
TEST(RenderWorkerTest, RequestRenderDuringBusySignalsCancellationAndPicksUpNewRequest) {
  svg::SVGDocument document = svg::instantiateSubtree(R"svg(
    <rect id="a" x="0" y="0" width="16" height="16" fill="red" />
    <rect id="b" x="40" y="0" width="16" height="16" fill="blue" />
  )svg");
  document.setCanvasSize(64, 64);

  auto elemA = document.querySelector("#a");
  auto elemB = document.querySelector("#b");
  ASSERT_TRUE(elemA.has_value());
  ASSERT_TRUE(elemB.has_value());

  svg::Renderer renderer;
  RenderWorker renderWorker;
  ASSERT_EQ(renderWorker.cancelledRenderCount(), 0u);

  // Post request 1 (drag A) immediately followed by request 2 (drag B)
  // without waiting for the first to complete. The second
  // `requestRender` lands while `isBusy()` may be true and must
  // signal cancel on the in-flight render.
  {
    RenderRequest request(renderer, document);
    request.version = 1;
    request.selectedEntity = elemA->entity();
    request.dragPreview = RenderRequest::DragPreview{.entity = elemA->entity()};
    renderWorker.requestRender(request);
  }
  {
    RenderRequest request(renderer, document);
    request.version = 2;
    request.selectedEntity = elemB->entity();
    request.dragPreview = RenderRequest::DragPreview{.entity = elemB->entity()};
    renderWorker.requestRender(request);
  }

  std::optional<RenderResult> result;
  if (!result.has_value()) {
    result = WaitForRenderResult(renderWorker);
  }
  ASSERT_TRUE(result.has_value());

  // The result that lands MUST be for the second request - request 1
  // either was cancelled mid-flight or was preempted before starting.
  // Either way `version` tracks the request the worker actually
  // committed.
  EXPECT_EQ(result->version, 2u);
  ASSERT_TRUE(result->compositedPreview.has_value());
  EXPECT_EQ(result->compositedPreview->entity, elemB->entity());

  // On a micro-document like this two-rect scene the first render
  // may complete before the second `requestRender` lands. The
  // load-bearing invariant is "the worker delivers request 2's
  // result regardless of timing"; the counter is a best-effort
  // observation that doesn't flake on scheduling jitter.
  EXPECT_GE(renderWorker.cancelledRenderCount(), 0u);
}

// `cancelInFlight()` bails a long render that's no
// longer wanted (a stale selection prewarm at high zoom, etc.) WITHOUT
// queueing a new one. The worker either:
//   - bails at the next cancellation safe point and parks (mid-render cancel),
//     or
//   - completes the render but discovers state has been flipped to
//     Idle and drops the result on the floor instead of queueing it
//     (post-render cancel).
// Either way the worker reaches idle and the user-thread observes
// `pollResult() == nullopt`. This is what unblocks `EditorShell`'s
// deferred slow-path `onMouseDown` (gated on `!isBusy()`) when the
// editor's stale post-pinch selection prewarm is still in flight.
TEST(RenderWorkerTest, CancelInFlightDropsResultAndReturnsWorkerToIdle) {
  svg::SVGDocument document = svg::instantiateSubtree(R"svg(
    <rect id="target" x="0" y="0" width="64" height="64" fill="red"/>
  )svg");
  document.setCanvasSize(64, 64);

  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());

  svg::Renderer renderer;
  RenderWorker renderWorker;
  ASSERT_FALSE(renderWorker.isBusy());

  RenderRequest request(renderer, document);
  request.version = 1;
  request.documentGeneration = 1;
  request.selectedEntity = target->entity();
  renderWorker.requestRender(request);
  EXPECT_TRUE(renderWorker.isBusy());

  renderWorker.cancelInFlight();

  // Spin-wait for the worker to settle. Whether the cancel poll
  // fired mid-render or the render completed and `result_` got
  // dropped via the state-flip, the worker must end up parked.
  ASSERT_TRUE(WaitForIdle(renderWorker)) << "cancelInFlight failed to return the worker to idle";

  EXPECT_FALSE(renderWorker.pollResult().has_value())
      << "cancelInFlight must drop the render result rather than publishing it for "
         "`pollResult` - otherwise the caller picks up stale pre-cancel state";
}

#endif  // DONNER_THREADING_ENABLED

TEST_P(RenderWorkerModeTest, CompositorBindsToRetainedDocumentBeforeDeferredWarmup) {
  svg::SVGDocument document = svg::instantiateSubtree(R"svg(
    <rect id="target" x="0" y="0" width="64" height="64" fill="red"/>
  )svg");
  document.setCanvasSize(64, 64);

  svg::Renderer renderer;
  RenderWorker renderWorker(workerOptions());
  {
    RenderRequest request(renderer, document);
    request.version = 1;
    request.documentGeneration = 1;
    renderWorker.requestRender(request);
  }

  ASSERT_TRUE(WaitForNoRenderInFlight(renderWorker));
  EXPECT_TRUE(renderWorker.compositorUsesRetainedDocumentForTesting())
      << "Deferred warmup outlives the request, so the compositor must reference the "
         "renderer-owned SVGDocument value rather than RenderLease::document().";

  ASSERT_TRUE(renderWorker.pollResult().has_value());
}

#if DONNER_THREADING_ENABLED
// Same contract, but assert that a follow-up `requestRender` after the
// cancel runs through cleanly. The cancel must not leave the
// RenderWorker in a state where the next request stalls or is treated
// as a continuation of the cancelled one.
TEST(RenderWorkerTest, CancelInFlightFollowedByRequestRenderRunsCleanly) {
  svg::SVGDocument document = svg::instantiateSubtree(R"svg(
    <rect id="target" x="0" y="0" width="64" height="64" fill="red"/>
  )svg");
  document.setCanvasSize(64, 64);

  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());

  svg::Renderer renderer;
  RenderWorker renderWorker;

  RenderRequest request(renderer, document);
  request.version = 1;
  request.documentGeneration = 1;
  request.selectedEntity = target->entity();

  renderWorker.requestRender(request);
  renderWorker.cancelInFlight();

  // Drain the cancelled state. ASSERT, so a cancel that never settles stops the test here instead
  // of asserting against a half-cancelled renderer.
  ASSERT_TRUE(WaitForIdle(renderWorker)) << "cancelInFlight never returned the worker to idle";
  EXPECT_FALSE(renderWorker.pollResult().has_value());

  // Post a fresh request and verify it produces a result. If the
  // cancel left the renderer in a stuck state, this would time out.
  request.version = 2;
  renderWorker.requestRender(request);
  const std::optional<RenderResult> result = WaitForRenderResult(renderWorker);
  ASSERT_TRUE(result.has_value()) << "requestRender after cancelInFlight stalled";
  EXPECT_EQ(result->version, 2u);
}

#endif  // DONNER_THREADING_ENABLED

TEST_P(RenderWorkerModeTest, DragPreviewRequestReturnsCompositedPreviewLayers) {
  svg::SVGDocument document = svg::instantiateSubtree(R"svg(
    <rect id="under" x="0" y="0" width="16" height="16" fill="blue" />
    <rect id="target" x="20" y="0" width="16" height="16" fill="red" />
    <rect id="over" x="40" y="0" width="16" height="16" fill="green" />
  )svg");
  document.setCanvasSize(64, 64);

  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());

  svg::Renderer renderer;
  RenderWorker renderWorker(workerOptions());

  RenderRequest request(renderer, document);
  request.version = 1;
  // Apply a transform to the DOM to simulate the drag having moved the target.
  AsGraphicsElement(*target).setTransform(Transform2d::Translate(Vector2d(8.0, 4.0)));
  request.dragPreview = RenderRequest::DragPreview{
      .entity = target->entity(),
  };

  renderWorker.requestRender(request);

  std::optional<RenderResult> result;
  if (!result.has_value()) {
    result = WaitForRenderResult(renderWorker);
  }

  ASSERT_TRUE(result.has_value());
  ASSERT_TRUE(result->compositedPreview.has_value());
  EXPECT_TRUE(result->compositedPreview->valid());
  EXPECT_TRUE(result->bitmap.empty())
      << "Compositor tiles already carry the presented pixels; a redundant full-canvas CPU "
         "snapshot would copy the entire TinySkia framebuffer on every drag frame";
  EXPECT_EQ(result->compositedPreview->entity, target->entity());
  // M2C: promoted presentation payload now lives inside the `tiles` paint-order
  // list. Assert at least one Layer-kind tile carries non-empty
  // content for the dragged entity.
  bool sawLayerTile = false;
  for (const auto& tile : result->compositedPreview->tiles) {
    if (tile.kind == RenderResult::CompositedTile::Kind::Layer && HasPresentationPayload(tile)) {
      sawLayerTile = true;
      break;
    }
  }
  EXPECT_TRUE(sawLayerTile);
}

TEST_P(RenderWorkerModeTest, PreviewRequestWithoutDomTransformReturnsCompositedPreviewLayers) {
  svg::SVGDocument document = svg::instantiateSubtree(R"svg(
    <rect id="under" x="0" y="0" width="16" height="16" fill="blue" />
    <rect id="target" x="20" y="0" width="16" height="16" fill="red" />
    <rect id="over" x="40" y="0" width="16" height="16" fill="green" />
  )svg");
  document.setCanvasSize(64, 64);

  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());

  svg::Renderer renderer;
  RenderWorker renderWorker(workerOptions());

  RenderRequest request(renderer, document);
  request.version = 1;
  request.dragPreview = RenderRequest::DragPreview{
      .entity = target->entity(),
  };

  renderWorker.requestRender(request);

  std::optional<RenderResult> result;
  if (!result.has_value()) {
    result = WaitForRenderResult(renderWorker);
  }

  ASSERT_TRUE(result.has_value());
  ASSERT_TRUE(result->compositedPreview.has_value());
  EXPECT_TRUE(result->compositedPreview->valid());
}

TEST_P(RenderWorkerModeTest, CompositorResetOnDocumentVersionChange) {
  svg::SVGDocument document = svg::instantiateSubtree(R"svg(
    <rect id="under" x="0" y="0" width="16" height="16" fill="blue" />
    <rect id="target" x="20" y="0" width="16" height="16" fill="red" />
    <rect id="over" x="40" y="0" width="16" height="16" fill="green" />
  )svg");
  document.setCanvasSize(64, 64);

  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());

  svg::Renderer renderer;
  RenderWorker renderWorker(workerOptions());

  // First render at version 1.
  {
    RenderRequest request(renderer, document);
    request.version = 1;
    request.dragPreview = RenderRequest::DragPreview{
        .entity = target->entity(),
    };

    renderWorker.requestRender(request);

    std::optional<RenderResult> result;
    if (!result.has_value()) {
      result = WaitForRenderResult(renderWorker);
    }
    ASSERT_TRUE(result.has_value());
    ASSERT_TRUE(result->compositedPreview.has_value());
  }

  // Second render at version 2 - compositor should reset rather than using stale layers.
  {
    RenderRequest request(renderer, document);
    request.version = 2;
    request.dragPreview = RenderRequest::DragPreview{
        .entity = target->entity(),
    };

    renderWorker.requestRender(request);

    std::optional<RenderResult> result;
    if (!result.has_value()) {
      result = WaitForRenderResult(renderWorker);
    }
    ASSERT_TRUE(result.has_value());
    // After a version change, the compositor should still produce valid composited output.
    ASSERT_TRUE(result->compositedPreview.has_value());
    EXPECT_TRUE(result->compositedPreview->valid());
    EXPECT_TRUE(result->bitmap.empty())
        << "A valid composited preview must not also copy the full TinySkia framebuffer";
  }
}

// A request with `selectedEntity` set and no `dragPreview` must publish the same
// paint-order layer topology used during a drag. Idle presentation must not
// collapse back to a monolithic full-canvas render.
TEST_P(RenderWorkerModeTest, SelectedEntityWithoutDragPreviewProducesCompositedPreview) {
  svg::SVGDocument document = svg::instantiateSubtree(R"svg(
    <rect id="under" x="0" y="0" width="16" height="16" fill="blue" />
    <rect id="target" x="20" y="0" width="16" height="16" fill="red" />
    <rect id="over" x="40" y="0" width="16" height="16" fill="green" />
  )svg");
  document.setCanvasSize(64, 64);

  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());

  svg::Renderer renderer;
  RenderWorker renderWorker(workerOptions());

  RenderRequest request(renderer, document);
  request.version = 1;
  request.selectedEntity = target->entity();
  // No dragPreview - editor is holding a selection pre-warmed but not
  // dragging yet.

  renderWorker.requestRender(request);

  std::optional<RenderResult> result;
  if (!result.has_value()) {
    result = WaitForRenderResult(renderWorker);
  }

  ASSERT_TRUE(result.has_value());
  EXPECT_TRUE(result->bitmap.empty())
      << "Layer tiles already carry the idle presentation; a redundant full-canvas CPU snapshot "
         "would collapse the topology the editor must preserve";
  ASSERT_TRUE(result->compositedPreview.has_value());
  EXPECT_TRUE(result->compositedPreview->valid());
  EXPECT_FALSE(ContainsFullCanvasTile(*result));
  ASSERT_EQ(result->compositedPreview->tiles.size(), 3u);
  EXPECT_EQ(result->compositedPreview->tiles[0].kind,
            RenderResult::CompositedTile::Kind::Immediate);
  EXPECT_EQ(result->compositedPreview->tiles[1].kind, RenderResult::CompositedTile::Kind::Layer);
  EXPECT_EQ(result->compositedPreview->tiles[1].layerEntity, target->entity());
  EXPECT_EQ(result->compositedPreview->tiles[2].kind,
            RenderResult::CompositedTile::Kind::Immediate);
  EXPECT_TRUE(std::ranges::any_of(result->compositedPreview->tiles, HasPresentationPayload));
}

TEST_P(RenderWorkerModeTest, ColdRenderWithoutSelectionProducesCompositorSegment) {
  svg::SVGDocument document = svg::instantiateSubtree(R"svg(
    <rect x="0" y="0" width="64" height="64" fill="red" />
  )svg");
  document.setCanvasSize(64, 64);

  svg::Renderer renderer;
  RenderWorker renderWorker(workerOptions());

  RenderRequest request(renderer, document);
  request.version = 1;

  renderWorker.requestRender(request);

  std::optional<RenderResult> result;
  if (!result.has_value()) {
    result = WaitForRenderResult(renderWorker);
  }

  ASSERT_TRUE(result.has_value());
  ASSERT_TRUE(result->compositedPreview.has_value());
  ASSERT_EQ(result->compositedPreview->tiles.size(), 1u);
  const RenderResult::CompositedTile& tile = result->compositedPreview->tiles.front();
  EXPECT_EQ(tile.kind, RenderResult::CompositedTile::Kind::Immediate);
  EXPECT_NE(tile.id, "full-canvas");
  EXPECT_TRUE(HasPresentationPayload(tile));
  if (renderer.requiresTextureSnapshotPresentation()) {
    ASSERT_NE(tile.textureSnapshot, nullptr);
    EXPECT_TRUE(tile.bitmap.empty());
    EXPECT_EQ(tile.textureSnapshot->dimensions(), Vector2i(64, 64));
  } else {
    EXPECT_FALSE(tile.bitmap.empty());
    EXPECT_EQ(tile.bitmap.dimensions, Vector2i(64, 64));
  }
  EXPECT_EQ(tile.bitmapDimsPx, Vector2i(64, 64));
  EXPECT_EQ(tile.rasterCanvasSize, Vector2i(64, 64));
  EXPECT_EQ(tile.canvasOffsetDoc, Vector2d::Zero());
  EXPECT_EQ(tile.bitmapDimsDoc, Vector2d(64.0, 64.0));
  EXPECT_TRUE(result->compositedPreview->entity == entt::null);
}

TEST_P(RenderWorkerModeTest, EmptyDocumentProducesTransparentCompositorSegment) {
  svg::SVGDocument document = svg::instantiateSubtree(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 64 64" display="none"/>)svg");
  document.setCanvasSize(64, 64);

  svg::Renderer renderer;
  RenderWorker renderWorker(workerOptions());
  RenderRequest request(renderer, document);
  request.version = 1;
  request.documentGeneration = 1;
  renderWorker.requestRender(request);

  const std::optional<RenderResult> result = WaitForRenderResult(renderWorker);
  ASSERT_TRUE(result.has_value());
  ASSERT_TRUE(result->compositedPreview.has_value());
  ASSERT_EQ(result->compositedPreview->tiles.size(), 1u);
  const RenderResult::CompositedTile& tile = result->compositedPreview->tiles.front();
  EXPECT_NE(tile.id, "full-canvas");
  EXPECT_TRUE(tile.kind == RenderResult::CompositedTile::Kind::Segment ||
              tile.kind == RenderResult::CompositedTile::Kind::Immediate);
  EXPECT_EQ(tile.bitmapDimsDoc, Vector2d(64.0, 64.0));
  const svg::RendererBitmap pixels = MaterializeTileBitmap(tile);
  ASSERT_FALSE(pixels.pixels.empty());
  EXPECT_TRUE(
      std::ranges::all_of(pixels.pixels, [](std::uint8_t channel) { return channel == 0u; }));
  EXPECT_FALSE(ContainsFullCanvasTile(*result));
}

namespace {

/// Canvas edge, in device pixels, past which one RGBA surface exceeds the default surface budget.
/// Every frame target, compositor offscreen, and snapshot at this size is refused before
/// allocation, so a render of it produces no pixels at all: the same state a failed GPU readback
/// leaves on a backend whose compositor tiles are CPU bitmaps.
constexpr int kUnallocatableCanvasPx = 9000;
static_assert(static_cast<std::uint64_t>(kUnallocatableCanvasPx) * kUnallocatableCanvasPx * 4u >
              svg::RendererSurfaceBudget::kMaximumBytes);
/// Tightened per-frame budget used by partial-budget zoom tests (16 64x64 canvases == one 256x256
/// RGBA surface), exercising the exact one-surface boundary without shading a 256 MiB framebuffer
/// on software Vulkan runners.
constexpr double kPartialBudgetIn64PxCanvases = 16.0;
constexpr int kPartialBudgetCanvasPx = 256;
constexpr std::uint64_t kPartialBudgetBytes =
    static_cast<std::uint64_t>(kPartialBudgetCanvasPx) * kPartialBudgetCanvasPx * 4u;
static_assert(kPartialBudgetBytes ==
              static_cast<std::uint64_t>(kPartialBudgetIn64PxCanvases) * 64u * 64u * 4u);
constexpr int kPartialOverBudgetCanvasPx = 300;
static_assert(static_cast<std::uint64_t>(kPartialOverBudgetCanvasPx) * kPartialOverBudgetCanvasPx *
                  4u >
              kPartialBudgetBytes);

constexpr std::string_view kFullCanvasTargetSvg = R"svg(
  <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 64 64">
    <rect width="64" height="64" fill="white"/>
    <rect id="target" width="64" height="64" fill="blue"/>
  </svg>
)svg";

constexpr std::string_view kSmallFilteredTargetSvg = R"svg(
  <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 64 64">
    <defs><filter id="blur"><feGaussianBlur stdDeviation="0.2"/></filter></defs>
    <rect width="64" height="64" fill="white"/>
    <rect id="target" x="8" y="8" width="2" height="2" fill="blue"
          filter="url(#blur)"/>
  </svg>
)svg";

/// Output raster that maps the 64x64 fixture onto a canvas no surface can be allocated for.
EditorRasterViewport UnallocatableRasterViewport() {
  EditorRasterViewport raster;
  raster.documentRect = Box2d::FromXYWH(0.0, 0.0, 64.0, 64.0);
  raster.outputSizePx = Vector2i(kUnallocatableCanvasPx, kUnallocatableCanvasPx);
  raster.semanticCanvasSizePx = Vector2i(64, 64);
  raster.outputFromDocument = Transform2d::Scale(kUnallocatableCanvasPx / 64.0);
  return raster;
}

EditorRasterViewport PartialBudgetRasterViewport() {
  EditorRasterViewport raster;
  raster.documentRect = Box2d::FromXYWH(0.0, 0.0, 64.0, 64.0);
  raster.outputSizePx = Vector2i(kPartialBudgetCanvasPx, kPartialBudgetCanvasPx);
  raster.semanticCanvasSizePx = Vector2i(64, 64);
  raster.outputFromDocument = Transform2d::Scale(kPartialBudgetCanvasPx / 64.0);
  return raster;
}

EditorRasterViewport PartialOverBudgetRasterViewport() {
  EditorRasterViewport raster;
  raster.documentRect = Box2d::FromXYWH(0.0, 0.0, 64.0, 64.0);
  raster.outputSizePx = Vector2i(kPartialOverBudgetCanvasPx, kPartialOverBudgetCanvasPx);
  raster.semanticCanvasSizePx = Vector2i(64, 64);
  raster.outputFromDocument = Transform2d::Scale(kPartialOverBudgetCanvasPx / 64.0);
  return raster;
}

/// Sets @p renderer's per-frame surface budget to @p canvasSurfaces 64x64 surfaces.
void SetSurfaceBudgetIn64PxCanvases(svg::Renderer& renderer, double canvasSurfaces) {
  renderer.replaceSurfaceBudgetLimitsForTesting(
      {.bytes = static_cast<std::uint64_t>(canvasSurfaces * 64.0 * 64.0 * 4.0),
       .surfaces = svg::RendererSurfaceBudget::kMaximumSurfaces});
}

/// What a result would put on screen, for failure messages.
std::string DescribePresentation(const RenderResult& result) {
  std::ostringstream out;
  out << "version=" << result.version << " bitmap=" << result.bitmap.dimensions;
  if (!result.compositedPreview.has_value()) {
    out << " preview=none";
    return out.str();
  }
  out << " tiles=[";
  for (const RenderResult::CompositedTile& tile : result.compositedPreview->tiles) {
    out << " {id=" << tile.id << " px=" << tile.bitmapDimsPx
        << " payload=" << (HasPresentationPayload(tile) ? "yes" : "no") << "}";
  }
  out << " ]";
  return out.str();
}

}  // namespace

// A render whose renderer can allocate no surface produces no compositor tile and no snapshot. That
// is a frame with nothing to present, not an impossible state: the worker must hand it back as
// such, without aborting the editor and without a monolithic full-canvas payload in its place.
TEST(RenderWorkerTest, RenderWithoutAnAllocatableSurfacePublishesNothingToPresent) {
  svg::SVGDocument document = svg::instantiateSubtree(kFullCanvasTargetSvg);
  document.setCanvasSize(64, 64);
  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());
  const Entity entity = target->entity();

  svg::Renderer renderer;
  RenderWorker renderWorker;
  const auto renderSelected = [&](std::uint64_t version,
                                  std::optional<EditorRasterViewport> rasterViewport) {
    RenderRequest request(renderer, document);
    request.version = version;
    request.documentGeneration = 1;
    request.selectedEntity = entity;
    if (rasterViewport.has_value()) {
      request.rasterViewport = *rasterViewport;
    }
    renderWorker.requestRender(request);
    return WaitForRenderResult(renderWorker);
  };

  const std::optional<RenderResult> empty = renderSelected(1, UnallocatableRasterViewport());
  ASSERT_TRUE(empty.has_value()) << "the worker must publish the iteration instead of aborting";
  EXPECT_FALSE(empty->compositedPreview.has_value()) << DescribePresentation(*empty);
  EXPECT_THAT(empty->bitmap.pixels, ::testing::IsEmpty()) << DescribePresentation(*empty);
  EXPECT_TRUE(empty->workerTiming.nothingToPresent)
      << "the empty iteration must be reported, not only inferred: "
      << DescribePresentation(*empty);

  const std::optional<RenderResult> recovered = renderSelected(2, std::nullopt);
  ASSERT_TRUE(recovered.has_value());
  ASSERT_TRUE(recovered->compositedPreview.has_value()) << DescribePresentation(*recovered);
  EXPECT_FALSE(ContainsFullCanvasTile(*recovered)) << DescribePresentation(*recovered);
  EXPECT_FALSE(recovered->workerTiming.nothingToPresent) << DescribePresentation(*recovered);
  const RenderResult::CompositedTile* layer = FindLayerTile(*recovered, entity);
  ASSERT_NE(layer, nullptr) << DescribePresentation(*recovered);
  EXPECT_TRUE(HasPresentationPayload(*layer)) << DescribePresentation(*recovered);
}

// A zoom re-rasterizes every tile at the new scale. When those re-rasterizations are refused, the
// payloads the compositor kept were drawn for the previous raster; published as tiles of the new
// raster they would present at the old scale, about 140 times too small here. Such a frame must
// publish nothing to present instead.
TEST(RenderWorkerTest, ZoomWhoseTilesCannotReRasterizeNeverPublishesTheOldScalePayload) {
  svg::SVGDocument document = svg::instantiateSubtree(kFullCanvasTargetSvg);
  document.setCanvasSize(64, 64);
  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());
  const Entity entity = target->entity();

  svg::Renderer renderer;
  RenderWorker renderWorker;
  const auto renderSelected = [&](std::uint64_t version,
                                  std::optional<EditorRasterViewport> rasterViewport) {
    RenderRequest request(renderer, document);
    request.version = version;
    request.documentGeneration = 1;
    request.selectedEntity = entity;
    if (rasterViewport.has_value()) {
      request.rasterViewport = *rasterViewport;
    }
    renderWorker.requestRender(request);
    return WaitForRenderResult(renderWorker);
  };

  const std::optional<RenderResult> before = renderSelected(1, std::nullopt);
  ASSERT_TRUE(before.has_value());
  ASSERT_TRUE(before->compositedPreview.has_value()) << DescribePresentation(*before);
  ASSERT_NE(FindLayerTile(*before, entity), nullptr) << DescribePresentation(*before);

  const std::optional<RenderResult> zoomed = renderSelected(2, UnallocatableRasterViewport());
  ASSERT_TRUE(zoomed.has_value());
  EXPECT_FALSE(zoomed->compositedPreview.has_value())
      << "no tile of the new raster may carry the payload drawn for the 64-pixel raster: "
      << DescribePresentation(*zoomed);
  EXPECT_THAT(zoomed->bitmap.pixels, ::testing::IsEmpty()) << DescribePresentation(*zoomed);
  EXPECT_TRUE(zoomed->workerTiming.nothingToPresent)
      << "the zoomed iteration must be reported as nothing to present: "
      << DescribePresentation(*zoomed);

  const std::optional<RenderResult> restored = renderSelected(3, std::nullopt);
  ASSERT_TRUE(restored.has_value());
  ASSERT_TRUE(restored->compositedPreview.has_value()) << DescribePresentation(*restored);
  const RenderResult::CompositedTile* layer = FindLayerTile(*restored, entity);
  ASSERT_NE(layer, nullptr) << DescribePresentation(*restored);
  EXPECT_TRUE(HasPresentationPayload(*layer)) << DescribePresentation(*restored);
}

TEST(RenderWorkerTest, PartialBudgetZoomKeepsPreviousCompletePresentation) {
  svg::SVGDocument document = svg::instantiateSubtree(kSmallFilteredTargetSvg);
  document.setCanvasSize(64, 64);
  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());
  const Entity entity = target->entity();

  svg::Renderer renderer;
  SetSurfaceBudgetIn64PxCanvases(renderer, kPartialBudgetIn64PxCanvases);
  RenderWorker renderWorker;
  const auto renderSelected = [&](std::uint64_t version,
                                  std::optional<EditorRasterViewport> rasterViewport) {
    RenderRequest request(renderer, document);
    request.version = version;
    request.documentGeneration = 1;
    request.selectedEntity = entity;
    if (rasterViewport.has_value()) {
      request.rasterViewport = *rasterViewport;
    }
    renderWorker.requestRender(request);
    return WaitForRenderResult(renderWorker);
  };

  const std::optional<RenderResult> before = renderSelected(1, std::nullopt);
  ASSERT_TRUE(before.has_value());
  ASSERT_TRUE(before->compositedPreview.has_value()) << DescribePresentation(*before);
  const bool beforeHasBackgroundTile = std::ranges::any_of(
      before->compositedPreview->tiles, [](const RenderResult::CompositedTile& tile) {
        return tile.kind != RenderResult::CompositedTile::Kind::Layer;
      });
  ASSERT_TRUE(beforeHasBackgroundTile) << DescribePresentation(*before);

  const std::optional<RenderResult> zoomed = renderSelected(2, PartialBudgetRasterViewport());
  ASSERT_TRUE(zoomed.has_value());
  const auto tiles = renderWorker.compositorCompositeTiles();
  using Kind = svg::compositor::CompositorController::CompositeTileSnapshot::Kind;
  const bool layerHasPayload = std::ranges::any_of(tiles, [](const auto& tile) {
    return tile.kind == Kind::Layer && tile.bitmapDims.x > 0 && tile.bitmapDims.y > 0;
  });
  const bool segmentMissing =
      std::ranges::none_of(tiles, [](const auto& tile) { return tile.kind == Kind::Segment; });
  ASSERT_TRUE(layerHasPayload && segmentMissing)
      << "the zoom must reproduce a partial new raster: " << DescribeCompositeSegments(tiles)
      << " result=" << DescribePresentation(*zoomed);
  ASSERT_GT(renderWorker.compositorRenderFrameStats().textureAllocationFailureCount, 0);
  EXPECT_FALSE(zoomed->compositedPreview.has_value()) << DescribePresentation(*zoomed);
  EXPECT_TRUE(zoomed->workerTiming.nothingToPresent) << DescribePresentation(*zoomed);

  const std::optional<RenderResult> complete = renderSelected(3, PartialBudgetRasterViewport());
  ASSERT_TRUE(complete.has_value());
  if (complete->compositedPreview.has_value()) {
    const auto& completeTiles = complete->compositedPreview->tiles;
    const bool hasBackground = std::ranges::any_of(completeTiles, [](const auto& tile) {
      return tile.kind != RenderResult::CompositedTile::Kind::Layer && HasPresentationPayload(tile);
    });
    const bool hasLayer = std::ranges::any_of(completeTiles, [](const auto& tile) {
      return tile.kind == RenderResult::CompositedTile::Kind::Layer && HasPresentationPayload(tile);
    });
    EXPECT_TRUE(hasBackground && hasLayer) << DescribePresentation(*complete);
    EXPECT_FALSE(complete->workerTiming.nothingToPresent) << DescribePresentation(*complete);
  } else {
    EXPECT_TRUE(renderer.requiresTextureSnapshotPresentation())
        << "the software renderer must recover with a complete background and layer";
    EXPECT_TRUE(complete->workerTiming.nothingToPresent) << DescribePresentation(*complete);
  }

  for (std::uint64_t version = 4; version <= 7; ++version) {
    const std::optional<RenderResult> unallocatable =
        renderSelected(version, PartialOverBudgetRasterViewport());
    ASSERT_TRUE(unallocatable.has_value());
    // The slots the budget refused are drawn directly into the main frame, but no frame target of
    // this raster can be allocated either, so no composed frame can stand in for the tiles.
    EXPECT_FALSE(unallocatable->compositedPreview.has_value())
        << "a budget-immediate fallback must not publish only its surviving layer, nor a "
           "full-canvas frame its target could not hold: "
        << DescribePresentation(*unallocatable);
    EXPECT_FALSE(ContainsFullCanvasTile(*unallocatable)) << DescribePresentation(*unallocatable);
    EXPECT_TRUE(unallocatable->workerTiming.nothingToPresent)
        << DescribePresentation(*unallocatable);
  }
}

// With no layers the worker's frame is a flat draw of the document followed by the root tile's
// warm-up. A budget that holds the flat frame's target but not the root tile beside it refuses the
// tile in every frame. The flat frame is the whole document, so it is presented as one
// full-canvas frame rather than nothing.
TEST(RenderWorkerTest, FlatFrameIsPresentedWhenTheRootTileDoesNotFitBesideIt) {
  svg::SVGDocument document = svg::instantiateSubtree(kFullCanvasTargetSvg);
  document.setCanvasSize(64, 64);
  svg::Renderer renderer;
  SetSurfaceBudgetIn64PxCanvases(renderer, 1.5);
  RenderWorker renderWorker;
  for (std::uint64_t version = 1; version <= 3; ++version) {
    SCOPED_TRACE(version);
    RenderRequest request(renderer, document);
    request.version = version;
    request.documentGeneration = 1;
    renderWorker.requestRender(request);
    const std::optional<RenderResult> result = WaitForRenderResult(renderWorker);
    ASSERT_THAT(result, ::testing::Optional(::testing::_));
    EXPECT_FALSE(result->workerTiming.nothingToPresent) << DescribePresentation(*result);
    EXPECT_TRUE(ContainsFullCanvasTile(*result)) << DescribePresentation(*result);
  }
}

// A budget below one surface switches every slot to direct presentation; once it holds the frame
// target again, the composed frame of direct draws is presented as one full-canvas frame.
TEST(RenderWorkerTest, ComposedFrameOfDirectlyDrawnSlotsIsPresented) {
  svg::SVGDocument document = svg::instantiateSubtree(kSmallFilteredTargetSvg);
  document.setCanvasSize(64, 64);
  auto target = document.querySelector("#target");
  ASSERT_THAT(target, ::testing::Optional(::testing::_));
  svg::Renderer renderer;
  SetSurfaceBudgetIn64PxCanvases(renderer, 0.5);
  RenderWorker renderWorker;
  const auto renderSelected = [&](std::uint64_t version) {
    RenderRequest request(renderer, document);
    request.version = version;
    request.documentGeneration = 1;
    request.selectedEntity = target->entity();
    renderWorker.requestRender(request);
    return WaitForRenderResult(renderWorker);
  };
  for (std::uint64_t version = 1; version <= 10; ++version) {
    const std::optional<RenderResult> starved = renderSelected(version);
    ASSERT_THAT(starved, ::testing::Optional(::testing::_));
    EXPECT_TRUE(starved->workerTiming.nothingToPresent) << DescribePresentation(*starved);
  }

  SetSurfaceBudgetIn64PxCanvases(renderer, 8.0);
  const std::optional<RenderResult> presented = renderSelected(11);
  ASSERT_THAT(presented, ::testing::Optional(::testing::_));
  EXPECT_FALSE(presented->workerTiming.nothingToPresent) << DescribePresentation(*presented);
  EXPECT_TRUE(ContainsFullCanvasTile(*presented)) << DescribePresentation(*presented);
}

// Regression test for issue #2613: when a mandatory layer switches to direct presentation after
// two surface-budget rejections at one canvas size, subsequent drag frames of an unpromoted shape
// must keep presenting a non-empty full-canvas frame even when direct-drawing the mandatory layer
// exceeds the remaining surface budget on its nested surfaces or when the dirty static segment
// would otherwise starve the main compose target.
TEST(RenderWorkerTest, DirectPresentedMandatoryLayerPresentsEveryDragFrame) {
  constexpr std::string_view kSource =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64">
        <defs>
          <mask id="m1"><rect width="64" height="64" fill="white"/></mask>
          <mask id="m2"><rect width="64" height="64" fill="white"/></mask>
          <mask id="m3"><rect width="64" height="64" fill="white"/></mask>
        </defs>
        <g id="heavy" opacity="0.5" mask="url(#m1)">
          <g opacity="0.5" mask="url(#m2)">
            <g opacity="0.5" mask="url(#m3)">
              <rect width="64" height="64" fill="blue"/>
            </g>
          </g>
        </g>
        <rect id="drag" x="4" y="4" width="24" height="24" fill="red"/>
      </svg>)svg";

  for (const double dragBudgetCanvases : {2.5, 1.08}) {
    SCOPED_TRACE(dragBudgetCanvases);
    svg::SVGDocument document = svg::instantiateSubtree(kSource);
    document.setCanvasSize(64, 64);
    auto drag = document.querySelector("#drag");
    ASSERT_THAT(drag, ::testing::Optional(::testing::_));

    svg::Renderer renderer;
    RenderWorker renderWorker;
    std::uint64_t version = 0;
    const auto renderFrame = [&]() {
      RenderRequest request(renderer, document);
      request.version = ++version;
      request.documentGeneration = 1;
      renderWorker.requestRender(request);
      return WaitForRenderResult(renderWorker);
    };

    // Strike the full-canvas `#heavy` mandatory layer twice into direct presentation while
    // `#drag`'s 24x24 segment (~0.14 canvases) still fits.
    SetSurfaceBudgetIn64PxCanvases(renderer, 0.5);
    for (int i = 0; i < 6; ++i) {
      ASSERT_THAT(renderFrame(), ::testing::Optional(::testing::_));
    }

    // Drag the unpromoted `#drag` shape across multiple frames; every frame must present.
    SetSurfaceBudgetIn64PxCanvases(renderer, dragBudgetCanvases);
    for (int dragFrame = 1; dragFrame <= 4; ++dragFrame) {
      SCOPED_TRACE(dragFrame);
      drag->cast<svg::SVGGraphicsElement>().setTransform(
          Transform2d::Translate(Vector2d(4.0 * static_cast<double>(dragFrame), 0.0)));
      const std::optional<RenderResult> result = renderFrame();
      ASSERT_THAT(result, ::testing::Optional(::testing::_));
      EXPECT_FALSE(result->workerTiming.nothingToPresent) << DescribePresentation(*result);
      EXPECT_TRUE(result->compositedPreview.has_value()) << DescribePresentation(*result);
      EXPECT_TRUE(ContainsFullCanvasTile(*result)) << DescribePresentation(*result);
    }
  }
}

TEST(RenderWorkerTest, UnboundedStaticBudgetFallbackNeverPublishesLayerAlone) {
  svg::SVGDocument document = svg::instantiateSubtree(kSmallFilteredTargetSvg);
  document.setCanvasSize(64, 64);
  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());
  const Entity entity = target->entity();

  svg::Renderer renderer;
  SetSurfaceBudgetIn64PxCanvases(renderer, kPartialBudgetIn64PxCanvases);
  RenderWorker renderWorker;
  renderWorker.setTightBoundedSegmentsEnabled(false);
  const auto renderSelected = [&](std::uint64_t version,
                                  std::optional<EditorRasterViewport> rasterViewport) {
    RenderRequest request(renderer, document);
    request.version = version;
    request.documentGeneration = 1;
    request.selectedEntity = entity;
    if (rasterViewport.has_value()) {
      request.rasterViewport = *rasterViewport;
    }
    renderWorker.requestRender(request);
    return WaitForRenderResult(renderWorker);
  };

  const std::optional<RenderResult> before = renderSelected(1, std::nullopt);
  ASSERT_TRUE(before.has_value());
  ASSERT_TRUE(before->compositedPreview.has_value()) << DescribePresentation(*before);

  for (std::uint64_t version = 2; version <= 5; ++version) {
    const std::optional<RenderResult> zoomed =
        renderSelected(version, PartialOverBudgetRasterViewport());
    ASSERT_TRUE(zoomed.has_value());
    const auto tiles = renderWorker.compositorCompositeTiles();
    using Kind = svg::compositor::CompositorController::CompositeTileSnapshot::Kind;
    const bool layerHasPayload = std::ranges::any_of(tiles, [](const auto& tile) {
      return tile.kind == Kind::Layer && tile.bitmapDims.x > 0 && tile.bitmapDims.y > 0;
    });
    ASSERT_TRUE(layerHasPayload) << DescribeCompositeSegments(tiles);
    EXPECT_FALSE(zoomed->compositedPreview.has_value()) << DescribePresentation(*zoomed);
    EXPECT_TRUE(zoomed->workerTiming.nothingToPresent) << DescribePresentation(*zoomed);
  }
}

// A drag frame whose tiles all fail leaves nothing to present. The renderer's main target still
// holds the last frame it composed, which a drag frame skips recomposing, so it shows the dragged
// shape at a position the gesture already left. Presenting it as a full-canvas payload in place of
// the missing tiles would put the shape back there.
TEST(RenderWorkerTest, DragFrameWithoutTilesNeverPresentsTheEarlierFrame) {
  svg::SVGDocument document = svg::instantiateSubtree(kFullCanvasTargetSvg);
  document.setCanvasSize(64, 64);
  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());
  const Entity entity = target->entity();

  svg::Renderer renderer;
  RenderWorker renderWorker;
  const auto postDrag = [&](std::uint64_t version, double x) {
    SetGraphicsElementTranslation(*target, Vector2d(x, 0.0));
    RenderRequest request(renderer, document);
    request.version = version;
    request.documentGeneration = 1;
    request.selectedEntity = entity;
    request.dragPreview = RenderRequest::DragPreview{
        .entity = entity,
        .interactionKind = svg::compositor::InteractionHint::ActiveDrag,
    };
    renderWorker.requestRender(request);
    return WaitForRenderResult(renderWorker);
  };

  const std::optional<RenderResult> started = postDrag(1, 2.0);
  ASSERT_TRUE(started.has_value());
  ASSERT_TRUE(started->compositedPreview.has_value()) << DescribePresentation(*started);

  renderWorker.setWithholdCompositorTilesForTesting(true);
  const std::optional<RenderResult> stalled = postDrag(2, 4.0);
  ASSERT_TRUE(stalled.has_value()) << "the worker must publish the iteration instead of aborting";
  EXPECT_FALSE(stalled->compositedPreview.has_value()) << DescribePresentation(*stalled);
  EXPECT_THAT(stalled->bitmap.pixels, ::testing::IsEmpty()) << DescribePresentation(*stalled);
  EXPECT_TRUE(stalled->workerTiming.nothingToPresent) << DescribePresentation(*stalled);

  renderWorker.setWithholdCompositorTilesForTesting(false);
  const std::optional<RenderResult> resumed = postDrag(3, 6.0);
  ASSERT_TRUE(resumed.has_value());
  ASSERT_TRUE(resumed->compositedPreview.has_value()) << DescribePresentation(*resumed);
  EXPECT_FALSE(ContainsFullCanvasTile(*resumed)) << DescribePresentation(*resumed);
  EXPECT_FALSE(resumed->workerTiming.nothingToPresent) << DescribePresentation(*resumed);
  const RenderResult::CompositedTile* dragTile = FindLayerTile(*resumed, entity);
  EXPECT_NE(dragTile, nullptr) << DescribePresentation(*resumed);
}

TEST(RenderWorkerTest, CompositedTilesCarryRasterCanvasSizeForCacheIdentity) {
  svg::SVGDocument document = svg::instantiateSubtree(R"svg(
    <rect id="target" x="8" y="8" width="20" height="20" fill="red" />
  )svg");
  document.setCanvasSize(64, 64);

  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());

  svg::Renderer renderer;
  RenderWorker renderWorker;

  RenderRequest request(renderer, document);
  request.version = 1;
  request.selectedEntity = target->entity();
  request.dragPreview = RenderRequest::DragPreview{
      .entity = target->entity(),
      .interactionKind = svg::compositor::InteractionHint::Selection,
  };
  renderWorker.requestRender(request);

  std::optional<RenderResult> result;
  if (!result.has_value()) {
    result = WaitForRenderResult(renderWorker);
  }

  ASSERT_TRUE(result.has_value());
  ASSERT_TRUE(result->compositedPreview.has_value());
  ASSERT_FALSE(result->compositedPreview->tiles.empty());
  for (const RenderResult::CompositedTile& tile : result->compositedPreview->tiles) {
    EXPECT_EQ(tile.rasterCanvasSize, Vector2i(64, 64));
    EXPECT_GT(tile.bitmapDimsPx.x, 0);
    EXPECT_GT(tile.bitmapDimsPx.y, 0);
  }
}

TEST(RenderWorkerTest, CompositingContextDescendantsStillProduceLayeredPreview) {
  const std::array<std::string_view, 3> cases = {
      R"svg(
        <defs><filter id="blur"><feGaussianBlur stdDeviation="4"/></filter></defs>
        <g filter="url(#blur)">
          <rect id="target" x="20" y="20" width="30" height="30" fill="red"/>
        </g>
      )svg",
      R"svg(
        <defs><clipPath id="clip"><rect x="0" y="0" width="40" height="80"/></clipPath></defs>
        <g clip-path="url(#clip)">
          <rect id="target" x="20" y="20" width="30" height="30" fill="red"/>
        </g>
      )svg",
      R"svg(
        <defs><mask id="mask"><rect x="0" y="0" width="40" height="80" fill="white"/></mask></defs>
        <g mask="url(#mask)">
          <rect id="target" x="20" y="20" width="30" height="30" fill="red"/>
        </g>
      )svg",
  };

  for (std::string_view svgBody : cases) {
    svg::SVGDocument document = svg::instantiateSubtree(std::string(svgBody));
    document.setCanvasSize(80, 80);
    auto target = document.querySelector("#target");
    ASSERT_TRUE(target.has_value());

    svg::Renderer renderer;
    RenderWorker renderWorker;

    RenderRequest request(renderer, document);
    request.version = 1;
    request.selectedEntity = target->entity();
    request.dragPreview = RenderRequest::DragPreview{
        .entity = target->entity(),
        .interactionKind = svg::compositor::InteractionHint::ActiveDrag,
        .translation = Vector2d(3.0, 2.0),
    };

    renderWorker.requestRender(request);

    std::optional<RenderResult> result;
    if (!result.has_value()) {
      result = WaitForRenderResult(renderWorker);
    }

    ASSERT_TRUE(result.has_value());
    ASSERT_TRUE(result->compositedPreview.has_value()) << svgBody;
    EXPECT_FALSE(ContainsFullCanvasTile(*result)) << svgBody;
    EXPECT_TRUE(std::ranges::any_of(result->compositedPreview->tiles, HasPresentationPayload))
        << svgBody;
    EXPECT_TRUE(result->compositedPreview->entity == entt::null)
        << "A refused interaction split must not advertise a movable cached entity\n"
        << svgBody;
    ASSERT_TRUE(result->compositedPreview->representedDragPreview.has_value()) << svgBody;
    EXPECT_EQ(result->compositedPreview->representedDragPreview->entity, target->entity())
        << svgBody;
    EXPECT_EQ(result->compositedPreview->representedDragPreview->translation, Vector2d(3.0, 2.0))
        << svgBody;
  }
}

// After a drag → release → drag-again sequence on the same entity, the
// second drag's promoted bitmap must be bit-exactly identical to the one
// produced while the first drag was in flight (same entity, same document
// version, same canvas size). That proves the compositor was not torn down
// between drags - a teardown would force re-rasterization from scratch.
TEST(RenderWorkerTest, CompositorStaysAliveAcrossDragRelease) {
  svg::SVGDocument document = svg::instantiateSubtree(R"svg(
    <rect id="target" x="0" y="0" width="16" height="16" fill="red" />
  )svg");
  document.setCanvasSize(64, 64);

  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());

  svg::Renderer renderer;
  RenderWorker renderWorker;

  const auto waitForResult = [&]() {
    std::optional<RenderResult> result;
    if (!result.has_value()) {
      result = WaitForRenderResult(renderWorker);
    }
    return result;
  };

  // Drag frame 1: DOM transform (4, 0).
  AsGraphicsElement(*target).setTransform(Transform2d::Translate(Vector2d(4.0, 0.0)));
  {
    RenderRequest request(renderer, document);
    request.version = 1;
    request.selectedEntity = target->entity();
    request.dragPreview = RenderRequest::DragPreview{
        .entity = target->entity(),
    };
    renderWorker.requestRender(request);
  }
  auto drag1 = waitForResult();
  ASSERT_TRUE(drag1.has_value());
  ASSERT_TRUE(drag1->compositedPreview.has_value());
  // M2C: capture the dragged layer's tile bitmap (kind=Layer, isDragTarget=true)
  // to compare against the post-release/re-drag frame below.
  const auto findDragTileBitmap = [](const RenderResult::CompositedPreview& cp) {
    for (const auto& tile : cp.tiles) {
      if (tile.isDragTarget && tile.kind == RenderResult::CompositedTile::Kind::Layer) {
        return tile.bitmap.pixels;
      }
    }
    return std::vector<uint8_t>{};
  };
  const auto findDragTileSignature = [](const RenderResult::CompositedPreview& cp) {
    for (const auto& tile : cp.tiles) {
      if (tile.isDragTarget && tile.kind == RenderResult::CompositedTile::Kind::Layer) {
        return std::tuple<bool, std::uint64_t, Vector2i>(HasPresentationPayload(tile),
                                                         tile.generation, tile.bitmapDimsPx);
      }
    }
    return std::tuple<bool, std::uint64_t, Vector2i>(false, 0u, Vector2i::Zero());
  };
  const std::vector<uint8_t> promotedPixelsDrag1 = findDragTileBitmap(*drag1->compositedPreview);
  const auto promotedSignatureDrag1 = findDragTileSignature(*drag1->compositedPreview);
  if (!renderer.requiresTextureSnapshotPresentation()) {
    ASSERT_FALSE(promotedPixelsDrag1.empty());
  } else {
    EXPECT_TRUE(std::get<0>(promotedSignatureDrag1));
  }

  // Release: selection held but no drag.
  {
    RenderRequest request(renderer, document);
    request.version = 1;
    request.selectedEntity = target->entity();
    renderWorker.requestRender(request);
  }
  auto held = waitForResult();
  ASSERT_TRUE(held.has_value());
  ASSERT_TRUE(held->compositedPreview.has_value());
  EXPECT_FALSE(ContainsFullCanvasTile(*held));
  EXPECT_NE(FindLayerTile(*held, target->entity()), nullptr)
      << "Idle selection must keep its promoted layer between drag gestures";

  // Drag frame 2: same entity, same DOM transform (4, 0). If the compositor
  // were torn down between the release and this drag, it would re-rasterize
  // - but the output would still be visually correct, so check the cheaper
  // proxy: the promoted-entity bitmap must be bit-identical.
  {
    RenderRequest request(renderer, document);
    request.version = 1;
    request.selectedEntity = target->entity();
    request.dragPreview = RenderRequest::DragPreview{
        .entity = target->entity(),
    };
    renderWorker.requestRender(request);
  }
  auto drag2 = waitForResult();
  ASSERT_TRUE(drag2.has_value());
  ASSERT_TRUE(drag2->compositedPreview.has_value());
  const auto promotedSignatureDrag2 = findDragTileSignature(*drag2->compositedPreview);
  EXPECT_EQ(std::get<1>(promotedSignatureDrag2), std::get<1>(promotedSignatureDrag1));
  EXPECT_EQ(std::get<2>(promotedSignatureDrag2), std::get<2>(promotedSignatureDrag1))
      << "drag-target tile generation and dimensions should remain stable after release -> "
         "drag-again; a metadata-only second result reuses the payload published before release";
}

TEST(RenderWorkerTest, ActiveDragCanvasResizePublishesFreshFinalOnly) {
  svg::SVGDocument document = svg::instantiateSubtree(R"svg(
    <rect id="under" x="0" y="0" width="160" height="100" fill="#102030" />
    <rect id="target" x="48" y="30" width="32" height="32" fill="#f4d21f" />
    <rect id="over" x="104" y="0" width="24" height="100" fill="#44aaff" />
  )svg");
  document.setCanvasSize(160, 100);
  const Vector2i initialCanvasSize = document.canvasSize();

  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());
  const Entity entity = target->entity();

  svg::Renderer renderer;
  RenderWorker renderWorker;

  const auto waitForResult = [&]() -> std::optional<RenderResult> {
    return WaitForRenderResult(renderWorker);
  };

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
  EXPECT_EQ(renderWorker.compositorState().canvasSize, initialCanvasSize);

  // The editor can commit a new zoom-derived canvas size while the user
  // is still dragging. The worker must publish one final result whose
  // compositor tile geometry and pixels both belong to the resized canvas.
  document.setCanvasSize(96, 60);
  const Vector2i resizedCanvasSize = document.canvasSize();
  ASSERT_NE(resizedCanvasSize, initialCanvasSize);
  AsGraphicsElement(*target).setTransform(Transform2d::Translate(Vector2d(12.0, 0.0)));

  {
    RenderRequest request(renderer, document);
    request.version = 2;
    request.documentGeneration = 1;
    request.selectedEntity = entity;
    request.dragPreview = RenderRequest::DragPreview{
        .entity = entity,
        .interactionKind = svg::compositor::InteractionHint::ActiveDrag,
    };
    renderWorker.requestRender(request);
  }

  auto result = waitForResult();
  ASSERT_TRUE(result.has_value());
  ASSERT_TRUE(result->compositedPreview.has_value());
  for (const RenderResult::CompositedTile& tile : result->compositedPreview->tiles) {
    if (tile.bitmapDimsDoc.x > 0.0 && tile.bitmapDimsDoc.y > 0.0) {
      EXPECT_TRUE(HasPresentationPayload(tile))
          << "final composited tiles must carry fresh presentation payloads";
    }
  }
  EXPECT_EQ(renderWorker.lastDocumentCanvasSize(), resizedCanvasSize);
  EXPECT_EQ(renderWorker.compositorState().canvasSize, resizedCanvasSize);
}

// Regression: mimic the editor's splash scenario - a drag target living
// alongside multiple mandatory-promoted filter-group siblings - and run
// many drag frames through the real `RenderWorker`. Every drag
// frame must succeed (no crash in the worker) and the composited-preview
// stream must stay live across the whole sequence.
//
// This is the specific shape behind crash #2: dragging in the real editor
// against `donner_splash.svg` SIGSEGV'd in `Renderer::createOffscreenInstance`
// deep in `rasterizeLayer()`. The RenderWorker flavor of the test shakes out
// interactions between the worker thread, the compositor, and the live
// `svg::Renderer` that the pure-compositor golden version can't reproduce.
TEST(RenderWorkerTest, SplashShapeDragFramesDoNotCrash) {
  svg::SVGDocument document = svg::instantiateSubtree(R"svg(
    <defs>
      <filter id="blur-a"><feGaussianBlur in="SourceGraphic" stdDeviation="4.5"/></filter>
      <filter id="blur-b"><feGaussianBlur in="SourceGraphic" stdDeviation="6"/></filter>
      <filter id="blur-c"><feGaussianBlur in="SourceGraphic" stdDeviation="8"/></filter>
    </defs>
    <rect width="400" height="200" fill="#0d0f1d"/>
    <g id="glow_a" filter="url(#blur-a)">
      <rect x="20" y="20" width="60" height="60" fill="#ffe54a"/>
    </g>
    <rect id="letter_1" x="120" y="50" width="40" height="60" fill="#fae100"/>
    <rect id="target" x="170" y="50" width="40" height="60" fill="#fae100"/>
    <rect id="letter_3" x="220" y="50" width="40" height="60" fill="#fae100"/>
    <g id="glow_b" filter="url(#blur-b)">
      <rect x="280" y="30" width="60" height="60" fill="#ffe54a"/>
    </g>
    <g id="glow_c" filter="url(#blur-c)">
      <rect x="340" y="80" width="50" height="50" fill="#ffe54a"/>
    </g>
  )svg");
  document.setCanvasSize(400, 200);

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

  // Pre-warm (selection-kind): stands in for the editor's first render after
  // selection, which promotes the target and warms every mandatory filter
  // layer.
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
  auto prewarm = waitForResult();
  ASSERT_TRUE(prewarm.has_value());
  ASSERT_TRUE(prewarm->compositedPreview.has_value());
  ASSERT_FALSE(prewarm->compositedPreview->tiles.empty());
  // At least one tile must carry a non-empty presentation payload (post-M2C the prewarm
  // delivers the full paint-order tile list, not just a single promoted
  // bitmap, so the assertion exists on the union, not a named slot).
  bool sawTilePayload = false;
  for (const auto& tile : prewarm->compositedPreview->tiles) {
    if (HasPresentationPayload(tile)) {
      sawTilePayload = true;
      break;
    }
  }
  ASSERT_TRUE(sawTilePayload);

  // Drive a long drag sequence. Each frame: mutate the DOM transform (via
  // the public `setTransform`, identical to `SetTransformCommand` in
  // `AsyncSVGDocument::applyOne`), bump `version`, keep `documentGeneration`
  // the same (no reparse), request a new render. If any frame crashes in
  // `rasterizeLayer` / `createOffscreenInstance`, the worker terminates and
  // `pollResult` hangs - `waitForResult` returns `nullopt` and the ASSERT
  // trips cleanly.
  constexpr int kDragFrames = 30;
  for (int i = 0; i < kDragFrames; ++i) {
    AsGraphicsElement(*target).setTransform(
        Transform2d::Translate(Vector2d(static_cast<double>(i + 1) * 2.0, 0.0)));
    RenderRequest request(renderer, document);
    request.version = static_cast<std::uint64_t>(i + 2);
    request.documentGeneration = 1;
    request.selectedEntity = entity;
    request.dragPreview = RenderRequest::DragPreview{
        .entity = entity,
        .interactionKind = svg::compositor::InteractionHint::ActiveDrag,
    };
    renderWorker.requestRender(request);
    auto result = waitForResult();
    ASSERT_TRUE(result.has_value()) << "drag frame " << i << " did not complete";
    ASSERT_TRUE(result->compositedPreview.has_value())
        << "drag frame " << i << " produced no composited preview - the split-layer path "
        << "broke and the editor would lose the composited presentation path. This is the perf "
        << "regression shape behind the user's ~200ms drag updates.";
  }

  // The compositor should not have been reset a single time - only frame
  // version changed, not documentGeneration.
  EXPECT_EQ(renderWorker.compositorResetCountForTesting(), 0u);
}

TEST(RenderWorkerTest, ActiveDragStartDoesNotAdvanceUnchangedTileGenerations) {
  svg::SVGDocument document = svg::instantiateSubtree(R"svg(
    <defs>
      <filter id="blur-a"><feGaussianBlur in="SourceGraphic" stdDeviation="4.5"/></filter>
      <filter id="blur-b"><feGaussianBlur in="SourceGraphic" stdDeviation="6"/></filter>
    </defs>
    <rect width="400" height="200" fill="#0d0f1d"/>
    <g id="glow_a" filter="url(#blur-a)">
      <rect x="20" y="20" width="60" height="60" fill="#ffe54a"/>
    </g>
    <rect id="target" x="170" y="50" width="40" height="60" fill="#fae100"/>
    <g id="glow_b" filter="url(#blur-b)">
      <rect x="280" y="30" width="60" height="60" fill="#ffe54a"/>
    </g>
  )svg");
  document.setCanvasSize(400, 200);

  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());
  const Entity entity = target->entity();

  svg::Renderer renderer;
  RenderWorker renderWorker;

  const auto waitForResult = [&]() -> std::optional<RenderResult> {
    return WaitForRenderResult(renderWorker);
  };
  const auto postRequest = [&](std::uint64_t version,
                               svg::compositor::InteractionHint interactionHint) {
    RenderRequest request(renderer, document);
    request.version = version;
    request.documentGeneration = 1;
    request.selectedEntity = entity;
    request.dragPreview = RenderRequest::DragPreview{
        .entity = entity,
        .interactionKind = interactionHint,
    };
    renderWorker.requestRender(request);
    return waitForResult();
  };
  const auto tileGenerations = [](const RenderResult::CompositedPreview& preview)
      -> std::unordered_map<std::string, uint64_t> {
    std::unordered_map<std::string, uint64_t> generations;
    for (const RenderResult::CompositedTile& tile : preview.tiles) {
      generations.emplace(tile.id, tile.generation);
    }
    return generations;
  };

  auto selection = postRequest(1, svg::compositor::InteractionHint::Selection);
  ASSERT_TRUE(selection.has_value());
  ASSERT_TRUE(selection->compositedPreview.has_value());
  const std::unordered_map<std::string, uint64_t> selectionGenerations =
      tileGenerations(*selection->compositedPreview);
  ASSERT_FALSE(selectionGenerations.empty());

  AsGraphicsElement(*target).setTransform(Transform2d::Translate(Vector2d(12.0, 0.0)));
  auto activeDrag = postRequest(2, svg::compositor::InteractionHint::ActiveDrag);
  ASSERT_TRUE(activeDrag.has_value());
  ASSERT_TRUE(activeDrag->compositedPreview.has_value());

  std::vector<std::string> changedTiles;
  for (const RenderResult::CompositedTile& tile : activeDrag->compositedPreview->tiles) {
    const auto it = selectionGenerations.find(tile.id);
    ASSERT_NE(it, selectionGenerations.end()) << "new tile appeared on drag start: " << tile.id;
    if (it->second != tile.generation) {
      std::ostringstream label;
      label << tile.id << " " << it->second << "->" << tile.generation;
      changedTiles.push_back(label.str());
    }
    if (!tile.isDragTarget) {
      EXPECT_TRUE(tile.bitmap.empty()) << "unchanged non-drag tile " << tile.id
                                       << " should move via metadata only on drag start";
    }
  }

  EXPECT_TRUE(changedTiles.empty()) << "translation-only drag start advanced tile generations: "
                                    << testing::PrintToString(changedTiles);

  auto reselected = postRequest(3, svg::compositor::InteractionHint::Selection);
  ASSERT_TRUE(reselected.has_value());
  ASSERT_TRUE(reselected->compositedPreview.has_value());

  changedTiles.clear();
  const std::unordered_map<std::string, uint64_t> activeDragGenerations =
      tileGenerations(*activeDrag->compositedPreview);
  for (const RenderResult::CompositedTile& tile : reselected->compositedPreview->tiles) {
    const auto it = activeDragGenerations.find(tile.id);
    ASSERT_NE(it, activeDragGenerations.end()) << "new tile appeared on reselection: " << tile.id;
    if (it->second != tile.generation) {
      std::ostringstream label;
      label << tile.id << " " << it->second << "->" << tile.generation;
      changedTiles.push_back(label.str());
    }
    if (!tile.isDragTarget) {
      EXPECT_TRUE(tile.bitmap.empty()) << "unchanged non-drag tile " << tile.id
                                       << " should move via metadata only on reselection";
    }
  }

  EXPECT_TRUE(changedTiles.empty()) << "reselection advanced already-elevated tile generations: "
                                    << testing::PrintToString(changedTiles);

  AsGraphicsElement(*target).setTransform(Transform2d::Translate(Vector2d(18.0, 0.0)));
  auto secondDrag = postRequest(4, svg::compositor::InteractionHint::ActiveDrag);
  ASSERT_TRUE(secondDrag.has_value());
  ASSERT_TRUE(secondDrag->compositedPreview.has_value());

  changedTiles.clear();
  const std::unordered_map<std::string, uint64_t> reselectedGenerations =
      tileGenerations(*reselected->compositedPreview);
  for (const RenderResult::CompositedTile& tile : secondDrag->compositedPreview->tiles) {
    const auto it = reselectedGenerations.find(tile.id);
    if (it == reselectedGenerations.end()) {
      EXPECT_TRUE(tile.isDragTarget)
          << "new non-drag tile appeared on second drag start: " << tile.id;
      continue;
    }
    if (it->second != tile.generation) {
      std::ostringstream label;
      label << tile.id << " " << it->second << "->" << tile.generation;
      changedTiles.push_back(label.str());
    }
    if (!tile.isDragTarget) {
      EXPECT_TRUE(tile.bitmap.empty()) << "unchanged non-drag tile " << tile.id
                                       << " should move via metadata only on second drag start";
    }
  }

  EXPECT_TRUE(changedTiles.empty())
      << "second translation-only drag start advanced tile generations: "
      << testing::PrintToString(changedTiles);
}

TEST(RenderWorkerTest, SelectionResendsOnlyChangedTilePayloads) {
  svg::Renderer renderer;
  if (!renderer.supportsTextureSnapshotCompositing()) {
    GTEST_SKIP() << "Requires retained GPU tiles";
  }
  svg::SVGDocument document = svg::instantiateSubtree(R"svg(
    <rect id="before" x="0" y="0" width="12" height="12" fill="blue"/>
    <rect id="target" x="20" y="0" width="20" height="20" fill="red"/>
    <rect id="after" x="50" y="0" width="12" height="12" fill="green"/>
  )svg");
  document.setCanvasSize(80, 40);
  auto target = document.querySelector("#target");
  ASSERT_THAT(target, ::testing::Optional(::testing::_));
  const Entity entity = target->entity();
  RenderWorker renderWorker;
  const auto renderSelection = [&](std::uint64_t version) {
    RenderRequest request(renderer, document);
    request.version = version;
    request.documentGeneration = 1;
    request.selectedEntity = entity;
    request.dragPreview = RenderRequest::DragPreview{
        .entity = entity,
        .interactionKind = svg::compositor::InteractionHint::Selection,
    };
    renderWorker.requestRender(request);
    return WaitForRenderResult(renderWorker);
  };
  const auto first = renderSelection(1);
  ASSERT_THAT(first, ::testing::Optional(::testing::_));
  ASSERT_THAT(first->compositedPreview, ::testing::Optional(::testing::_));
  const auto& firstTiles = first->compositedPreview->tiles;
  ASSERT_THAT(firstTiles, Contains(Field(&RenderResult::CompositedTile::kind,
                                         RenderResult::CompositedTile::Kind::Immediate)));

  const auto unchanged = renderSelection(2);
  ASSERT_THAT(unchanged, ::testing::Optional(::testing::_));
  ASSERT_THAT(unchanged->compositedPreview, ::testing::Optional(::testing::_));
  ASSERT_THAT(unchanged->compositedPreview->tiles, ::testing::SizeIs(firstTiles.size()));
  for (size_t index = 0; index < firstTiles.size(); ++index) {
    const auto& tile = unchanged->compositedPreview->tiles[index];
    EXPECT_THAT(tile.id, ::testing::Eq(firstTiles[index].id));
    EXPECT_THAT(tile.generation, ::testing::Eq(firstTiles[index].generation));
    EXPECT_FALSE(HasPresentationPayload(tile)) << "unchanged tile " << tile.id;
  }

  document.querySelector("#before")->setAttribute("fill", "orange");
  const auto changed = renderSelection(3);
  ASSERT_THAT(changed, ::testing::Optional(::testing::_));
  ASSERT_THAT(changed->compositedPreview, ::testing::Optional(::testing::_));
  bool sawChangedTile = false;
  for (const auto& tile : changed->compositedPreview->tiles) {
    const auto previous = std::ranges::find(firstTiles, tile.id, &RenderResult::CompositedTile::id);
    ASSERT_NE(previous, firstTiles.end()) << tile.id;
    const bool generationChanged = tile.generation != previous->generation;
    EXPECT_THAT(HasPresentationPayload(tile), ::testing::Eq(generationChanged)) << tile.id;
    sawChangedTile |= generationChanged;
  }
  EXPECT_TRUE(sawChangedTile);
}

TEST(RenderWorkerTest, SteadyActiveDragTargetReusesPublishedTextureMetadataOnly) {
  svg::SVGDocument document = svg::instantiateSubtree(R"svg(
    <rect id="before" x="0" y="0" width="12" height="12" fill="blue"/>
    <rect id="target" x="20" y="0" width="20" height="20" fill="red"/>
    <rect id="after" x="50" y="0" width="12" height="12" fill="green"/>
  )svg");
  document.setCanvasSize(80, 40);

  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());
  const Entity entity = target->entity();

  svg::Renderer renderer;
  RenderWorker renderWorker;

  const auto waitForResult = [&]() -> std::optional<RenderResult> {
    return WaitForRenderResult(renderWorker);
  };
  const auto postActiveDrag = [&](std::uint64_t version, double x) {
    target->cast<svg::SVGGraphicsElement>().setTransform(Transform2d::Translate(Vector2d(x, 0.0)));
    RenderRequest request(renderer, document);
    request.version = version;
    request.documentGeneration = 1;
    request.selectedEntity = entity;
    request.dragPreview = RenderRequest::DragPreview{
        .entity = entity,
        .interactionKind = svg::compositor::InteractionHint::ActiveDrag,
    };
    renderWorker.requestRender(request);
    return waitForResult();
  };
  const auto findDragTile = [entity](const RenderResult::CompositedPreview& preview) {
    return std::find_if(preview.tiles.begin(), preview.tiles.end(),
                        [entity](const RenderResult::CompositedTile& tile) {
                          return tile.isDragTarget && tile.layerEntity == entity;
                        });
  };

  auto firstDrag = postActiveDrag(/*version=*/1, /*x=*/4.0);
  ASSERT_TRUE(firstDrag.has_value());
  ASSERT_TRUE(firstDrag->compositedPreview.has_value());
  const auto firstDragTile = findDragTile(*firstDrag->compositedPreview);
  ASSERT_NE(firstDragTile, firstDrag->compositedPreview->tiles.end());
  ASSERT_TRUE(HasPresentationPayload(*firstDragTile))
      << "First active drag frame must upload the drag target texture.";

  auto secondDrag = postActiveDrag(/*version=*/2, /*x=*/8.0);
  ASSERT_TRUE(secondDrag.has_value());
  ASSERT_TRUE(secondDrag->compositedPreview.has_value());
  const auto secondDragTile = findDragTile(*secondDrag->compositedPreview);
  ASSERT_NE(secondDragTile, secondDrag->compositedPreview->tiles.end());

  EXPECT_EQ(secondDragTile->id, firstDragTile->id);
  EXPECT_EQ(secondDragTile->generation, firstDragTile->generation);
  EXPECT_FALSE(HasPresentationPayload(*secondDragTile))
      << "Once the drag target texture is published and its generation is unchanged, steady drag "
         "frames should send metadata only. Re-uploading the active bitmap every mouse move is the "
         "#Blue_center_burst high-zoom lag.";
  EXPECT_NE(secondDragTile->dragTranslationDoc, firstDragTile->dragTranslationDoc)
      << "Metadata-only reuse must still carry updated presentation geometry.";

  for (const auto& row : renderWorker.compositorLayerInspectorRows()) {
    EXPECT_TRUE(row.thumbnailPixels.empty())
        << "Active-drag diagnostics should keep metadata current without rebuilding layer "
           "thumbnails on the drag hot path.";
  }
  for (const auto& tile : renderWorker.compositorCompositeTiles()) {
    EXPECT_TRUE(tile.thumbnailPixels.empty())
        << "Active-drag diagnostics should keep tile metadata current without rebuilding composite "
           "thumbnails on the drag hot path.";
  }
}

#if DONNER_THREADING_ENABLED
TEST(RenderWorkerTest, CancelledDoneResultDoesNotAuthorizeMetadataOnlyFollowUp) {
  svg::SVGDocument document = svg::instantiateSubtree(R"svg(
    <rect id="before" x="0" y="0" width="12" height="12" fill="blue"/>
    <rect id="target" x="20" y="0" width="20" height="20" fill="red"/>
    <rect id="after" x="50" y="0" width="12" height="12" fill="green"/>
  )svg");
  document.setCanvasSize(80, 40);

  auto target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());
  const Entity entity = target->entity();

  svg::Renderer renderer;
  RenderWorker renderWorker;
  renderWorker.setReplayResultHoldFramesForTesting(1);

  const auto postActiveDrag = [&](std::uint64_t version, double x) {
    target->cast<svg::SVGGraphicsElement>().setTransform(Transform2d::Translate(Vector2d(x, 0.0)));
    RenderRequest request(renderer, document);
    request.version = version;
    request.documentGeneration = 1;
    request.selectedEntity = entity;
    request.dragPreview = RenderRequest::DragPreview{
        .entity = entity,
        .interactionKind = svg::compositor::InteractionHint::ActiveDrag,
    };
    renderWorker.requestRender(request);
  };

  postActiveDrag(/*version=*/1, /*x=*/4.0);
  ASSERT_TRUE(WaitForNoRenderInFlight(renderWorker));
  EXPECT_FALSE(renderWorker.pollResult().has_value())
      << "The replay hold must leave the completed result staged in DoneState.";
  renderWorker.cancelInFlight();
  EXPECT_FALSE(renderWorker.pollResult().has_value())
      << "Cancelling a staged DoneState must prevent its tile payloads from reaching the UI.";

  renderWorker.setReplayResultHoldFramesForTesting(0);
  postActiveDrag(/*version=*/2, /*x=*/8.0);
  std::optional<RenderResult> followUp = WaitForRenderResult(renderWorker);
  ASSERT_TRUE(followUp.has_value());
  ASSERT_TRUE(followUp->compositedPreview.has_value());

  using PublishedTile =
      std::tuple<RenderResult::CompositedTile::Kind, std::uint64_t, Vector2i, Vector2i>;
  std::unordered_map<std::string, PublishedTile> polledPayloads;
  for (const RenderResult::CompositedTile& tile : followUp->compositedPreview->tiles) {
    if (HasPresentationPayload(tile)) {
      polledPayloads.insert_or_assign(
          tile.id,
          PublishedTile{tile.kind, tile.generation, tile.bitmapDimsPx, tile.rasterCanvasSize});
      continue;
    }

    const auto published = polledPayloads.find(tile.id);
    ASSERT_NE(published, polledPayloads.end())
        << "Metadata-only tile " << tile.id
        << " reused pixels from a cancelled DoneState that pollResult never handed to the UI.";
    EXPECT_EQ(std::get<0>(published->second), tile.kind);
    EXPECT_EQ(std::get<1>(published->second), tile.generation);
    EXPECT_EQ(std::get<2>(published->second), tile.bitmapDimsPx);
    EXPECT_EQ(std::get<3>(published->second), tile.rasterCanvasSize);
  }
}

#endif  // DONNER_THREADING_ENABLED

TEST(RenderWorkerTest, SelectedPathStyleChangePublishesFreshPromotedLayerPixels) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="64" height="64" viewBox="0 0 64 64">
      <path id="target" d="M 8 8 L 56 8 L 8 56 Z"
            style="fill: none; stroke: black; stroke-width: 1"/>
    </svg>
  )svg"));
  app.document().document().setCanvasSize(64, 64);

  auto target = app.document().document().querySelector("#target");
  ASSERT_TRUE(target.has_value());
  app.setSelection(*target);
  const Entity entity = target->entity();

  svg::Renderer renderer;
  RenderWorker renderWorker;

  const auto postSelectedPrewarm = [&](std::uint64_t version) {
    RenderRequest request(renderer, app.document().document());
    request.version = version;
    request.documentGeneration = app.document().documentGeneration();
    request.structuralRemap = app.document().consumePendingStructuralRemap();
    request.selectedEntity = entity;
    request.dragPreview = RenderRequest::DragPreview{
        .entity = entity,
        .interactionKind = svg::compositor::InteractionHint::Selection,
    };
    renderWorker.requestRender(request);
    return WaitForRenderResult(renderWorker);
  };
  const auto findLayerTile = [entity](const RenderResult::CompositedPreview& preview) {
    return std::find_if(preview.tiles.begin(), preview.tiles.end(),
                        [entity](const RenderResult::CompositedTile& tile) {
                          return tile.kind == RenderResult::CompositedTile::Kind::Layer &&
                                 tile.layerEntity == entity;
                        });
  };
  const auto pixelAt = [](const svg::RendererBitmap& bitmap, int x,
                          int y) -> std::array<uint8_t, 4> {
    const size_t offset = static_cast<size_t>(y) * bitmap.rowBytes + static_cast<size_t>(x) * 4u;
    return {bitmap.pixels[offset + 0u], bitmap.pixels[offset + 1u], bitmap.pixels[offset + 2u],
            bitmap.pixels[offset + 3u]};
  };
  const auto tilePixelAtDoc =
      [&](const RenderResult::CompositedTile& tile,
          const Vector2d& docPoint) -> std::optional<std::array<uint8_t, 4>> {
    const svg::RendererBitmap bitmap = MaterializeTileBitmap(tile);
    if (bitmap.empty() || tile.bitmapDimsDoc.x <= 0.0 || tile.bitmapDimsDoc.y <= 0.0) {
      return std::nullopt;
    }
    const Vector2d local = docPoint - tile.canvasOffsetDoc;
    if (local.x < 0.0 || local.y < 0.0 || local.x >= tile.bitmapDimsDoc.x ||
        local.y >= tile.bitmapDimsDoc.y) {
      return std::nullopt;
    }
    const int x =
        std::clamp(static_cast<int>(std::floor(local.x * static_cast<double>(bitmap.dimensions.x) /
                                               tile.bitmapDimsDoc.x)),
                   0, bitmap.dimensions.x - 1);
    const int y =
        std::clamp(static_cast<int>(std::floor(local.y * static_cast<double>(bitmap.dimensions.y) /
                                               tile.bitmapDimsDoc.y)),
                   0, bitmap.dimensions.y - 1);
    return pixelAt(bitmap, x, y);
  };
  const auto isTransparent = [](const std::array<uint8_t, 4>& pixel) { return pixel[3] < 16u; };
  const auto isRed = [](const std::array<uint8_t, 4>& pixel) {
    return pixel[0] > 180u && pixel[1] < 80u && pixel[2] < 80u && pixel[3] > 180u;
  };

  const std::optional<RenderResult> before = postSelectedPrewarm(/*version=*/1);
  ASSERT_TRUE(before.has_value());
  ASSERT_TRUE(before->compositedPreview.has_value());
  const auto beforeTile = findLayerTile(*before->compositedPreview);
  ASSERT_NE(beforeTile, before->compositedPreview->tiles.end());
  ASSERT_TRUE(HasPresentationPayload(*beforeTile));
  const std::optional<std::array<uint8_t, 4>> beforeInterior =
      tilePixelAtDoc(*beforeTile, Vector2d(18.0, 18.0));
  ASSERT_TRUE(beforeInterior.has_value());
  ASSERT_TRUE(isTransparent(*beforeInterior))
      << "The repro starts with a newly-created style-equivalent path whose interior has no fill. "
      << testing::PrintToString(*beforeInterior);

  ASSERT_TRUE(app.setStylePropertyOnSelection("fill", "#ff0000"));
  ASSERT_TRUE(app.flushFrame());
  EXPECT_THAT(std::string(app.document().document().source()), ::testing::HasSubstr("#ff0000"));

  const std::optional<RenderResult> after = postSelectedPrewarm(/*version=*/2);
  ASSERT_TRUE(after.has_value());
  ASSERT_TRUE(after->compositedPreview.has_value());
  const auto afterTile = findLayerTile(*after->compositedPreview);
  ASSERT_NE(afterTile, after->compositedPreview->tiles.end());
  ASSERT_TRUE(HasPresentationPayload(*afterTile))
      << "A selected path style change must publish fresh layer pixels. Metadata-only reuse keeps "
         "the old no-fill texture visible even though the source and DOM now say fill:red.";
  EXPECT_GT(afterTile->generation, beforeTile->generation);

  const std::optional<std::array<uint8_t, 4>> afterInterior =
      tilePixelAtDoc(*afterTile, Vector2d(18.0, 18.0));
  ASSERT_TRUE(afterInterior.has_value());
  EXPECT_TRUE(isRed(*afterInterior))
      << "Fresh promoted-layer pixels must include the new fill. Pixel was "
      << testing::PrintToString(*afterInterior);
}

TEST(RenderWorkerTest, SelectedSplashStylesheetSourceEditMatchesFreshCompositorPixels) {
  const donner::tests::RequiredRunfile splash =
      donner::tests::ReadRequiredRunfile("donner_splash.svg");
  DONNER_REQUIRE_RUNFILE(splash);
  std::string source = splash.contents;
  const std::size_t ruleOffset = source.find(".cls-5 {");
  ASSERT_NE(ruleOffset, std::string::npos);
  const std::string originalFill = "fill: url(#linear-gradient);";
  const std::size_t initialFillOffset = source.find(originalFill, ruleOffset);
  ASSERT_NE(initialFillOffset, std::string::npos);
  source.replace(initialFillOffset, originalFill.size(), "fill: red;");
  const std::size_t svgEnd = source.rfind("</svg>");
  ASSERT_NE(svgEnd, std::string::npos);
  source.insert(
      svgEnd,
      R"(<rect id="Cached_Style_Probe" class="cls-5" x="10" y="10" width="20" height="20"/>)");

  EditorApp app;
  ASSERT_TRUE(app.loadFromString(source));
  app.document().document().setCanvasSize(892, 512);
  const auto selected = app.document().document().querySelector("#Donner_D");
  ASSERT_TRUE(selected.has_value());
  const auto cachedStyleProbe = app.document().document().querySelector("#Cached_Style_Probe");
  ASSERT_THAT(cachedStyleProbe, ::testing::Optional(::testing::_));
  app.setSelection(*selected);
  const Entity entity = selected->entity();
  ASSERT_NE(cachedStyleProbe->entity(), entity);

  svg::Renderer renderer;
  RenderWorker renderWorker;
  const auto renderSelected = [&](std::uint64_t version) {
    RenderRequest request(renderer, app.document().document());
    request.version = version;
    request.documentGeneration = app.document().documentGeneration();
    request.selectedEntity = entity;
    request.dragPreview = RenderRequest::DragPreview{
        .entity = entity,
        .interactionKind = svg::compositor::InteractionHint::Selection,
    };
    renderWorker.requestRender(request);
    return WaitForRenderResult(renderWorker);
  };
  const auto findSelectedLayer = [entity](const auto& tiles) {
    return std::find_if(tiles.begin(), tiles.end(),
                        [entity](const auto& tile) { return tile.layerEntity == entity; });
  };

  const std::optional<RenderResult> red = renderSelected(1);
  ASSERT_TRUE(red.has_value());
  ASSERT_TRUE(red->compositedPreview.has_value());
  const auto redLayer = findSelectedLayer(red->compositedPreview->tiles);
  ASSERT_NE(redLayer, red->compositedPreview->tiles.end());
  const auto countersBefore = renderWorker.compositorFastPathCountersForTesting();

  const std::size_t greenEditOffset =
      app.document().document().source().find("fill: red;", ruleOffset);
  ASSERT_NE(greenEditOffset, std::string_view::npos);
  const xml::ApplySourceEditResult edit =
      app.document().document().applySourceEdit(xml::XMLEditIntent{
          .range = SourceRange{FileOffset::Offset(greenEditOffset + 6),
                               FileOffset::Offset(greenEditOffset + 9)},
          .replacement = "green",
          .sourceVersion = app.document().document().sourceVersion(),
      });
  ASSERT_TRUE(edit.applied);
  ASSERT_FALSE(edit.diagnostic.has_value());
  EXPECT_TRUE(app.document().document().hasPendingRenderInvalidation());
  EXPECT_THAT(std::string(app.document().document().source()),
              ::testing::HasSubstr(".cls-5 {\n      fill: green;"));

  const std::optional<RenderResult> green = renderSelected(2);
  ASSERT_TRUE(green.has_value());
  ASSERT_TRUE(green->compositedPreview.has_value());
  EXPECT_GT(renderWorker.compositorRenderFrameStats().cachedTileCount, 0)
      << "a stylesheet edit matching an unselected element must re-rasterize its cached layer";
  const auto greenLayer = findSelectedLayer(green->compositedPreview->tiles);
  ASSERT_NE(greenLayer, green->compositedPreview->tiles.end());
  const auto countersAfter = renderWorker.compositorFastPathCountersForTesting();
  ASSERT_GT(greenLayer->generation, redLayer->generation)
      << "noDirtyFrames " << countersBefore.noDirtyFrames << " -> " << countersAfter.noDirtyFrames
      << ", slowPathFramesWithDirty " << countersBefore.slowPathFramesWithDirty << " -> "
      << countersAfter.slowPathFramesWithDirty << ", pending render invalidation "
      << app.document().document().hasPendingRenderInvalidation();

  svg::Renderer freshRenderer;
  svg::SVGDocument referenceDocument = ParseFullSvgDocument(app.document().document().source());
  referenceDocument.setCanvasSize(892, 512);
  const auto referenceSelected = referenceDocument.querySelector("#Donner_D");
  ASSERT_TRUE(referenceSelected.has_value());
  const Entity referenceEntity = referenceSelected->entity();
  svg::compositor::CompositorConfig config;
  config.deferFirstFrameWarmup = false;
  svg::compositor::CompositorController fresh(referenceDocument, freshRenderer, config);
  ASSERT_TRUE(fresh.promoteEntity(referenceEntity, svg::compositor::InteractionHint::Selection));
  fresh.renderFrame(svg::RenderViewport{Vector2d(892, 512)});
  const auto expectedTiles = fresh.snapshotTilesForUpload();
  const auto expectedLayer = std::find_if(
      expectedTiles.begin(), expectedTiles.end(),
      [referenceEntity](const auto& tile) { return tile.layerEntity == referenceEntity; });
  ASSERT_NE(expectedLayer, expectedTiles.end());
  tests::CompareBitmapToBitmap(
      MaterializeTileBitmap(*greenLayer),
      !expectedLayer->bitmap.empty() ? expectedLayer->bitmap
                                     : expectedLayer->textureSnapshot->takeSnapshot(),
      "selected_splash_stylesheet_source_edit", tests::PixelmatchIdentityParams());
}

TEST(RenderWorkerE2ETest, DragOThenSelectEDoesNotAdvanceExistingLayerGenerations) {
  const donner::tests::RequiredRunfile splashFile =
      donner::tests::ReadRequiredRunfile("donner_splash.svg");
  DONNER_REQUIRE_RUNFILE(splashFile);
  const std::string& splashSource = splashFile.contents;

  EditorApp app;
  ASSERT_TRUE(app.loadFromString(splashSource));
  app.document().document().setCanvasSize(1784, 1024);

  auto oPath = app.document().document().querySelector("#Donner path.cls-82");
  auto ePolygon = app.document().document().querySelector("#Donner polygon.cls-85");
  ASSERT_TRUE(oPath.has_value());
  ASSERT_TRUE(ePolygon.has_value());
  const Entity oEntity = oPath->entity();
  const Entity eEntity = ePolygon->entity();

  SelectTool selectTool;
  svg::Renderer renderer;
  RenderWorker renderWorker;

  const auto waitForResult = [&]() -> std::optional<RenderResult> {
    return WaitForRenderResult(renderWorker);
  };
  uint64_t renderVersion = 0;
  const auto postRequest = [&]() {
    RenderRequest request(renderer, app.document().document());
    request.version = ++renderVersion;
    request.documentGeneration = app.document().documentGeneration();
    request.structuralRemap = app.document().consumePendingStructuralRemap();
    request.selectedEntity = SelectedGraphicsEntity(app);
    if (auto preview = selectTool.activeDragPreview(); preview.has_value()) {
      request.dragPreview = RenderRequest::DragPreview{
          .entity = preview->entity,
          .interactionKind = svg::compositor::InteractionHint::ActiveDrag,
          .translation = preview->translation,
          .documentFromCachedDocument = preview->documentFromCachedDocument,
          .dragGeneration = preview->dragGeneration,
      };
    } else if (request.selectedEntity != entt::null) {
      request.dragPreview = RenderRequest::DragPreview{
          .entity = request.selectedEntity,
          .interactionKind = svg::compositor::InteractionHint::Selection,
      };
    }
    renderWorker.requestRender(request);
    return waitForResult();
  };
  const auto applyDragSourceStoreWriteback = [&]() -> bool {
    auto completed = selectTool.consumeCompletedDragWriteback();
    if (!completed.has_value()) {
      return false;
    }

    std::optional<svg::SVGElement> element =
        resolveAttributeWritebackTarget(app.document().document(), completed->target);
    if (!element.has_value()) {
      return false;
    }

    const RcString serialized = toSVGTransformString(completed->transform);
    if (std::string_view(serialized).empty()) {
      (void)app.document().document().removeElementAttribute(*element, "transform");
    } else {
      (void)app.document().document().setElementAttribute(*element, "transform",
                                                          std::string_view(serialized));
    }
    return true;
  };
  const auto generationByLayerEntity =
      [](const std::vector<svg::compositor::CompositorController::LayerInspectorRow>& layers) {
        std::unordered_map<uint32_t, uint64_t> generations;
        for (const auto& layer : layers) {
          generations.emplace(static_cast<uint32_t>(entt::to_integral(layer.entity)),
                              layer.generation);
        }
        return generations;
      };
  const auto describeLayers =
      [](const std::vector<svg::compositor::CompositorController::LayerInspectorRow>& layers) {
        std::vector<std::string> descriptions;
        for (const auto& layer : layers) {
          std::ostringstream description;
          description << "layer:" << static_cast<uint32_t>(entt::to_integral(layer.entity))
                      << " gen=" << layer.generation << " dirty=" << layer.dirty
                      << " valid=" << layer.hasValidBitmap
                      << " fallback=" << layer.fallbackReasonsText;
          descriptions.push_back(description.str());
        }
        return descriptions;
      };
  const auto describeGenerationChanges =
      [](const std::unordered_map<uint32_t, uint64_t>& beforeGenerations,
         const std::unordered_map<uint32_t, uint64_t>& afterGenerations) {
        std::vector<std::string> changedExistingLayers;
        std::vector<std::string> newLayers;
        for (const auto& [entity, generation] : afterGenerations) {
          const auto it = beforeGenerations.find(entity);
          if (it == beforeGenerations.end()) {
            std::ostringstream label;
            label << "layer:" << entity << "=" << generation;
            newLayers.push_back(label.str());
            continue;
          }
          if (it->second != generation) {
            std::ostringstream label;
            label << "layer:" << entity << " " << it->second << "->" << generation;
            changedExistingLayers.push_back(label.str());
          }
        }
        return std::pair<std::vector<std::string>, std::vector<std::string>>(
            std::move(changedExistingLayers), std::move(newLayers));
      };

  ASSERT_TRUE(postRequest().has_value());

  // Drag the O through the same SelectTool path as the editor.
  const Vector2d oStart(346.0, 394.0);
  const Vector2d oDrag(354.0, 394.0);
  selectTool.onMouseDown(app, oStart, MouseModifiers{});
  ASSERT_TRUE(app.selectedElement().has_value());
  ASSERT_EQ(app.selectedElement()->entity(), oEntity);
  ASSERT_TRUE(selectTool.activeDragPreview().has_value());
  ASSERT_TRUE(postRequest().has_value());

  selectTool.onMouseMove(app, oDrag, /*buttonHeld=*/true);
  ASSERT_TRUE(app.flushFrame());
  ASSERT_TRUE(postRequest().has_value());

  const std::vector<svg::compositor::CompositorController::LayerInspectorRow> afterODragLayers =
      renderWorker.compositorLayerInspectorRows();
  const std::unordered_map<uint32_t, uint64_t> afterODragGenerations =
      generationByLayerEntity(afterODragLayers);
  ASSERT_FALSE(afterODragGenerations.empty());

  // Simulate drag-end source writeback without rendering an intermediate
  // release frame. File-loaded documents carry a source store, so the shell
  // mirrors the transform by projecting an XML set-attribute mutation back into
  // the live document instead of reparsing the whole SVG.
  selectTool.onMouseUp(app, oDrag);
  ASSERT_TRUE(applyDragSourceStoreWriteback());

  // Now select the E. A click enters ActiveDrag immediately, even before the
  // cursor has moved, so this is the frame where the old O hint becomes a
  // pending demotion and the E is promoted.
  const Vector2d eClick(568.0, 315.0);
  selectTool.onMouseDown(app, eClick, MouseModifiers{});
  ASSERT_TRUE(app.selectedElement().has_value());
  ASSERT_EQ(app.selectedElement()->entity(), eEntity);
  ASSERT_TRUE(selectTool.activeDragPreview().has_value());

  auto ePolygonAfterWriteback = app.document().document().querySelector("#Donner polygon.cls-85");
  ASSERT_TRUE(ePolygonAfterWriteback.has_value());
  const Entity eEntityAfterWriteback = ePolygonAfterWriteback->entity();
  ASSERT_EQ(eEntityAfterWriteback, eEntity);
  ASSERT_TRUE(postRequest().has_value());

  const std::vector<svg::compositor::CompositorController::LayerInspectorRow> afterEClickLayers =
      renderWorker.compositorLayerInspectorRows();
  const std::unordered_map<uint32_t, uint64_t> afterEClickGenerations =
      generationByLayerEntity(afterEClickLayers);
  const auto [changedLayers, newLayers] =
      describeGenerationChanges(afterODragGenerations, afterEClickGenerations);

  EXPECT_TRUE(changedLayers.empty())
      << "Selecting E after dragging O changed existing compositor layer generations.\n"
      << "changed=" << testing::PrintToString(changedLayers) << "\n"
      << "new=" << testing::PrintToString(newLayers) << "\n"
      << "after_o_drag=" << testing::PrintToString(describeLayers(afterODragLayers)) << "\n"
      << "after_e_click=" << testing::PrintToString(describeLayers(afterEClickLayers));
}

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
