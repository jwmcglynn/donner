#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <optional>
#include <string_view>

#include "donner/base/AsyncifySuspendProbe.h"
#include "donner/base/ParseWarningSink.h"
#include "donner/base/ThreadingConfig.h"
#include "donner/base/tasks/TaskScheduler.h"
#include "donner/base/tests/ParseResultTestUtils.h"
#include "donner/editor/RenderWorker.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/parser/SVGParser.h"
#include "donner/svg/renderer/Renderer.h"

namespace donner::editor {
namespace {

using ::testing::Eq;
using ::testing::Field;
using ::testing::Optional;

svg::SVGDocument ParseTestDocument() {
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  auto parsed = svg::parser::SVGParser::ParseSVG(
      R"(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 64 48">)"
      R"(<rect width="64" height="48" fill="#2060e0"/>)"
      R"(</svg>)",
      warnings);
  EXPECT_FALSE(parsed.hasError());
  svg::SVGDocument doc = std::move(parsed.result());
  doc.setCanvasSize(64, 48);
  return doc;
}

TEST(RenderWorkerInlineTests, ModeResolutionFollowsBuildAndSchedulerConfig) {
  if (const char* expected = std::getenv("DONNER_EXPECT_THREADING_ENABLED")) {
    EXPECT_THAT(std::string_view(expected), Eq(DONNER_THREADING_ENABLED ? "1" : "0"));
  }
#if DONNER_THREADING_ENABLED
  {
    RenderWorker worker({.startMode = RenderWorkerStartMode::Deferred});
    EXPECT_THAT(worker.mode(), Eq(RenderThreadMode::Dedicated));
  }
  {
    RenderWorker worker({.mode = RenderThreadMode::Inline});
    EXPECT_THAT(worker.mode(), Eq(RenderThreadMode::Inline));
    EXPECT_FALSE(worker.workerStartedForTesting());
  }
  {
    tasks::TaskScheduler disabledScheduler(tasks::TaskSchedulerOptions{.workerCount = 0});
    ASSERT_TRUE(disabledScheduler.threadingDisabledByConfiguration());
    RenderWorker worker({.scheduler = &disabledScheduler});
    EXPECT_THAT(worker.mode(), Eq(RenderThreadMode::Inline));
    EXPECT_FALSE(worker.workerStartedForTesting());
  }
  {
    tasks::TaskScheduler disabledScheduler(tasks::TaskSchedulerOptions{.workerCount = 0});
    RenderWorker worker({
        .startMode = RenderWorkerStartMode::Deferred,
        .mode = RenderThreadMode::Dedicated,
        .scheduler = &disabledScheduler,
    });
    EXPECT_THAT(worker.mode(), Eq(RenderThreadMode::Dedicated));
  }
  {
    tasks::TaskScheduler threadedScheduler(tasks::TaskSchedulerOptions{.workerCount = 1});
    ASSERT_FALSE(threadedScheduler.threadingDisabledByConfiguration());
    RenderWorker worker({
        .startMode = RenderWorkerStartMode::Deferred,
        .scheduler = &threadedScheduler,
    });
    EXPECT_THAT(worker.mode(), Eq(RenderThreadMode::Dedicated));
  }
#else
  {
    RenderWorker worker;
    EXPECT_THAT(worker.mode(), Eq(RenderThreadMode::Inline));
    EXPECT_FALSE(worker.workerStartedForTesting());
  }
  EXPECT_DEATH((void)RenderWorker({.mode = RenderThreadMode::Dedicated}),
               "Dedicated RenderWorker requires threading enabled");
#endif
}

TEST(RenderWorkerInlineTests, RequestRenderCompletesSynchronouslyInSingleThreadedDom) {
  svg::SVGDocument document = ParseTestDocument();
  ASSERT_EQ(document.threadingMode(), svg::ThreadingMode::SingleThreaded);
  svg::Renderer renderer({.threading = svg::RendererThreading::Serial});

  RenderWorker worker({.mode = RenderThreadMode::Inline});
  EXPECT_FALSE(worker.workerStartedForTesting());
  EXPECT_FALSE(worker.isBusy());
  EXPECT_FALSE(worker.isBusyWithIdleWake());
  EXPECT_FALSE(worker.hasUnpolledResult());

  std::atomic<int> wakeCount{0};
  worker.setWakeCallback([&wakeCount] { wakeCount.fetch_add(1, std::memory_order_relaxed); });

  RenderRequest request(renderer, document);
  request.version = 7u;
  request.documentGeneration = 3u;
  request.captureCpuSnapshot = true;

  worker.requestRender(request);

  EXPECT_FALSE(worker.isBusy());
  EXPECT_FALSE(worker.isBusyWithIdleWake());
  EXPECT_TRUE(worker.hasUnpolledResult());
  EXPECT_TRUE(worker.isBusyOrHasUnpolledResult());
  EXPECT_TRUE(worker.isBusyOrHasUnpolledResultWithIdleWake());
  EXPECT_FALSE(worker.hasRenderInFlightForTesting());
  EXPECT_THAT(document.threadingMode(), Eq(svg::ThreadingMode::SingleThreaded));
  EXPECT_THAT(wakeCount.load(std::memory_order_relaxed), Eq(1));

  // Inline mode has no in-flight work to cancel.
  worker.cancelInFlight();
  EXPECT_THAT(worker.cancelledRenderCount(), Eq(0u));
  EXPECT_FALSE(worker.isFontResourceAdoptionSafe());

  const std::optional<RenderResult> result = worker.pollResult();
  ASSERT_THAT(result, Optional(Field(&RenderResult::version, Eq(7u))));
  EXPECT_THAT(result->documentGeneration, Eq(3u));
  EXPECT_FALSE(result->bitmap.empty());
  EXPECT_THAT(result->bitmap.dimensions, Eq(Vector2i(64, 48)));
  EXPECT_FALSE(worker.hasUnpolledResult());
  EXPECT_TRUE(worker.isFontResourceAdoptionSafe());
  EXPECT_THAT(worker.pollResult(), Eq(std::nullopt));
}

/// A document whose root viewBox is `10 10 20 20` for the first two seconds, then `0 0 40 40`.
svg::SVGDocument ParseAnimatedViewBoxDocument() {
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  auto parsed = svg::parser::SVGParser::ParseSVG(
      R"(<svg xmlns="http://www.w3.org/2000/svg" width="40" height="40" viewBox="0 0 40 40">)"
      R"(<set attributeName="viewBox" to="10 10 20 20" dur="2s"/>)"
      R"(<rect width="40" height="40" fill="#2060e0"/></svg>)",
      warnings);
  EXPECT_THAT(parsed, NoParseError());
  svg::SVGDocument document = std::move(parsed.result());
  document.setCanvasSize(40, 40);
  return document;
}

/// Matches a tile that starts at the captured document origin and has the document size.
testing::Matcher<const RenderResult::CompositedTile&> CoversDocument(const Vector2d& sizeDoc) {
  return testing::AllOf(
      Field("canvasOffsetDoc", &RenderResult::CompositedTile::canvasOffsetDoc,
            Eq(Vector2d::Zero())),
      Field("bitmapDimsDoc", &RenderResult::CompositedTile::bitmapDimsDoc, Eq(sizeDoc)));
}

/// Without an explicit viewport the raster covers the presented viewBox, so its tile and the
/// captured document origin use that viewBox and not the authored one.
TEST(RenderWorkerInlineTests, DefaultViewportFollowsTheAnimatedViewBox) {
  svg::SVGDocument document = ParseAnimatedViewBoxDocument();
  svg::Renderer renderer({.threading = svg::RendererThreading::Serial});
  RenderWorker worker({.mode = RenderThreadMode::Inline});
  std::uint64_t version = 0;
  const auto renderAt = [&](double time) {
    document.setTime(time);
    renderer.draw(document);
    RenderRequest request(renderer, document);
    request.version = ++version;
    request.captureCpuSnapshot = true;
    worker.requestRender(request);
    return worker.pollResult();
  };

  const std::optional<RenderResult> animated = renderAt(1.0);
  ASSERT_THAT(animated, Optional(testing::_));
  ASSERT_THAT(animated->capturedPresentation, testing::NotNull());
  EXPECT_THAT(animated->capturedPresentation->documentOrigin(), Eq(Vector2d(10.0, 10.0)));
  ASSERT_THAT(animated->compositedPreview, Optional(testing::_));
  EXPECT_THAT(animated->compositedPreview->tiles,
              testing::ElementsAre(CoversDocument(Vector2d(20.0, 20.0))));

  const std::optional<RenderResult> ended = renderAt(3.0);
  ASSERT_THAT(ended, Optional(testing::_));
  ASSERT_THAT(ended->capturedPresentation, testing::NotNull());
  EXPECT_THAT(ended->capturedPresentation->documentOrigin(), Eq(Vector2d::Zero()));
  ASSERT_THAT(ended->compositedPreview, Optional(testing::_));
  EXPECT_THAT(ended->compositedPreview->tiles,
              testing::ElementsAre(CoversDocument(Vector2d(40.0, 40.0))));
}

/// The first frame at a new time changes the presented viewBox. The tile offset and the captured
/// origin must use the same one, because the presenter adds them.
TEST(RenderWorkerInlineTests, TileOffsetAndCapturedOriginAgreeWhenTheViewBoxChanges) {
  svg::SVGDocument document = ParseAnimatedViewBoxDocument();
  svg::Renderer renderer({.threading = svg::RendererThreading::Serial});
  RenderWorker worker({.mode = RenderThreadMode::Inline});
  document.setTime(3.0);
  renderer.draw(document);

  document.setTime(1.0);
  RenderRequest request(renderer, document);
  request.version = 1u;
  request.captureCpuSnapshot = true;
  request.rasterViewport.documentRect = Box2d::FromXYWH(10.0, 10.0, 20.0, 20.0);
  request.rasterViewport.outputSizePx = Vector2i(40, 40);
  request.rasterViewport.semanticCanvasSizePx = Vector2i(40, 40);
  request.rasterViewport.outputFromDocument =
      Transform2d::Translate(Vector2d(-10.0, -10.0)) * Transform2d::Scale(Vector2d(2.0, 2.0));
  worker.requestRender(request);

  const std::optional<RenderResult> result = worker.pollResult();
  ASSERT_THAT(result, Optional(testing::_));
  ASSERT_THAT(result->capturedPresentation, testing::NotNull());
  ASSERT_THAT(result->compositedPreview, Optional(testing::_));
  ASSERT_THAT(result->compositedPreview->tiles, testing::SizeIs(1));
  EXPECT_THAT(result->compositedPreview->tiles.front().canvasOffsetDoc +
                  result->capturedPresentation->documentOrigin(),
              Eq(Vector2d(10.0, 10.0)));
}

TEST(RenderWorkerInlineTests, HoldFramesBehindKeepsUnpolledResultStaged) {
  svg::SVGDocument document = ParseTestDocument();
  svg::Renderer renderer({.threading = svg::RendererThreading::Serial});
  RenderWorker worker({.mode = RenderThreadMode::Inline});

  std::atomic<int> wakeCount{0};
  worker.setWakeCallback([&wakeCount] { wakeCount.fetch_add(1, std::memory_order_relaxed); });

  worker.setReplayResultHoldFramesForTesting(2);

  RenderRequest request(renderer, document);
  request.version = 11u;
  request.captureCpuSnapshot = true;
  worker.requestRender(request);

  EXPECT_FALSE(worker.isBusy());
  EXPECT_TRUE(worker.hasUnpolledResult());
  EXPECT_THAT(worker.pollResult(), Eq(std::nullopt));
  EXPECT_TRUE(worker.hasUnpolledResult());
  EXPECT_THAT(worker.pollResult(), Eq(std::nullopt));
  EXPECT_TRUE(worker.hasUnpolledResult());

  const std::optional<RenderResult> result = worker.pollResult();
  ASSERT_THAT(result, Optional(Field(&RenderResult::version, Eq(11u))));
  EXPECT_FALSE(worker.hasUnpolledResult());
  EXPECT_THAT(wakeCount.load(std::memory_order_relaxed), Eq(3));
}

TEST(RenderWorkerInlineTests, ShutdownIgnoresSubsequentInlineWorkAndNegativeBudgetsNoOp) {
  svg::SVGDocument document = ParseTestDocument();
  svg::Renderer renderer({.threading = svg::RendererThreading::Serial});
  RenderWorker worker({.mode = RenderThreadMode::Inline});

  int idlePollCount = 0;
  worker.setIdleMaintenance([&idlePollCount] { ++idlePollCount; }, [] { return true; });

  worker.runIdleWork(std::chrono::milliseconds(-5));
  EXPECT_THAT(idlePollCount, Eq(0));

  worker.shutdown();

  RenderRequest request(renderer, document);
  request.version = 19u;
  request.captureCpuSnapshot = true;
  worker.requestRender(request);
  EXPECT_FALSE(worker.hasUnpolledResult());
  EXPECT_THAT(worker.pollResult(), Eq(std::nullopt));

  worker.runIdleWork(std::chrono::milliseconds(5000));
  EXPECT_THAT(idlePollCount, Eq(0));
}

TEST(RenderWorkerInlineTests, RunIdleWorkHonorsBudgetAndRendersThumbnail) {
  svg::Renderer thumbnailRoot({.threading = svg::RendererThreading::Serial});
  RenderWorker worker({.mode = RenderThreadMode::Inline});

  int idlePollCount = 0;
  worker.setIdleMaintenance([&idlePollCount] { ++idlePollCount; }, [] { return true; });

  SampleThumbnailRenderRequest thumbRequest{
      .key = 42u,
      .taskGeneration = 1u,
      .source = R"(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 32 24">)"
                R"(<rect width="32" height="24" fill="#e03020"/>)"
                R"(</svg>)",
      .dimensions = Vector2i(32, 24),
      .nativeRenderer = &thumbnailRoot,
  };
  ASSERT_TRUE(worker.requestSampleThumbnail(std::move(thumbRequest)));

  // A zero budget runs no slices.
  worker.runIdleWork(std::chrono::milliseconds(0));
  EXPECT_THAT(idlePollCount, Eq(0));
  EXPECT_THAT(worker.pollSampleThumbnailResult(), Eq(std::nullopt));

  // When an earlier slice exhausts the budget, later slices wait for the next idle call.
  worker.setIdleMaintenance(
      [&idlePollCount] {
        ++idlePollCount;
        const auto stopAt = std::chrono::steady_clock::now() + std::chrono::milliseconds(3);
        while (std::chrono::steady_clock::now() < stopAt) {}
      },
      [] { return true; });
  worker.runIdleWork(std::chrono::milliseconds(1));
  EXPECT_THAT(idlePollCount, Eq(1));
  EXPECT_THAT(worker.pollSampleThumbnailResult(), Eq(std::nullopt));

  // A positive budget services idle maintenance and renders the queued thumbnail.
  worker.setIdleMaintenance([&idlePollCount] { ++idlePollCount; }, [] { return true; });
  worker.runIdleWork(std::chrono::milliseconds(5000));
  EXPECT_THAT(idlePollCount, Eq(2));
  const std::optional<SampleThumbnailRenderResult> thumbResult = worker.pollSampleThumbnailResult();
  ASSERT_THAT(thumbResult, Optional(Field(&SampleThumbnailRenderResult::key, Eq(42u))));
  EXPECT_THAT(thumbResult->outcome, Eq(SampleThumbnailRenderOutcome::Rendered));
  EXPECT_FALSE(thumbResult->bitmap.empty());
  EXPECT_THAT(thumbResult->bitmap.dimensions, Eq(Vector2i(32, 24)));
}

TEST(RenderWorkerInlineTests, CompositorRenderAttributesTileYieldSuspendKind) {
  svg::SVGDocument document = ParseTestDocument();
  svg::Renderer renderer({.threading = svg::RendererThreading::Serial});
  RenderWorker worker({.mode = RenderThreadMode::Inline});

  BeginSuspendFrame();
  RenderRequest request(renderer, document);
  request.version = 1u;
  request.captureCpuSnapshot = true;
  worker.requestRender(request);

  const std::optional<RenderResult> result = worker.pollResult();
  ASSERT_THAT(result, Optional(Field(&RenderResult::version, Eq(1u))));

  const FrameSuspendTotals totals = EndSuspendFrame();
  EXPECT_GT(totals.count, 0u);
  EXPECT_GT(totals.countByKind[static_cast<std::size_t>(SuspendKind::TileYield)], 0u);
  EXPECT_EQ(totals.countByKind[static_cast<std::size_t>(SuspendKind::GpuReadback)], 0u);
  EXPECT_EQ(totals.countByKind[static_cast<std::size_t>(SuspendKind::DeviceWait)], 0u);
  EXPECT_EQ(totals.countByKind[static_cast<std::size_t>(SuspendKind::Startup)], 0u);
}

}  // namespace
}  // namespace donner::editor
