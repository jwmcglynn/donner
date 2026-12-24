#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "donner/base/AsyncifySuspendProbe.h"
#include "donner/base/ParseWarningSink.h"
#include "donner/base/ThreadingConfig.h"
#include "donner/base/encoding/Base64.h"
#include "donner/base/tasks/TaskScheduler.h"
#include "donner/base/tests/BaseTestUtils.h"
#include "donner/base/tests/ParseResultTestUtils.h"
#include "donner/css/MediaEnvironment.h"
#include "donner/editor/RenderWorker.h"
#include "donner/editor/tests/BitmapGoldenCompare.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/SVGGraphicsElement.h"
#include "donner/svg/SVGSVGElement.h"
#include "donner/svg/internal/RenderingDiagnostics.h"
#include "donner/svg/parser/SVGParser.h"
#include "donner/svg/renderer/GifEncoder.h"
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

/// Renders one document through its own worker, the way the editor plays an animation.
class WorkerPlayback {
public:
  /// @param root Attributes of the root element after its size.
  /// @param children Markup placed before the artwork.
  /// @param width Root width; the height is 40.
  WorkerPlayback(const std::string& root, const std::string& children, int width = 40)
      : document_(Parse(root, children, width)) {}

  svg::SVGDocument& document() { return document_; }

  /// A raster viewport where one document unit is one output pixel.
  static EditorRasterViewport DocumentUnits() {
    EditorRasterViewport viewport;
    viewport.documentRect = Box2d::FromXYWH(0.0, 0.0, 40.0, 40.0);
    viewport.outputSizePx = Vector2i(40, 40);
    viewport.semanticCanvasSizePx = Vector2i(40, 40);
    return viewport;
  }

  /// Renders the current state once. A default-constructed \p viewport takes the worker's own.
  RenderResult render(const EditorRasterViewport& viewport,
                      std::optional<RenderRequest::DragPreview> drag = std::nullopt) {
    RenderRequest request(renderer_, document_);
    request.version = ++version_;
    request.captureCpuSnapshot = true;
    request.rasterViewport = viewport;
    request.dragPreview = std::move(drag);
    worker_.requestRender(request);
    std::optional<RenderResult> result = worker_.pollResult();
    EXPECT_THAT(result, Optional(testing::_));
    return result ? *std::move(result) : RenderResult();
  }

  /// Document preparations so far, whether they rebuilt the document or updated part of it.
  std::uint64_t preparations() const {
    const svg::internal::RenderingFrameWork work =
        svg::internal::CaptureRenderingFrameWork(document_);
    return work.fullRebuilds + work.retainedUpdates;
  }

private:
  static svg::SVGDocument Parse(const std::string& root, const std::string& children, int width) {
    ParseWarningSink warnings = ParseWarningSink::Disabled();
    auto parsed = svg::parser::SVGParser::ParseSVG(
        "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"" + std::to_string(width) +
            "\" height=\"40\" " + root + ">" + children +
            "<rect id=\"target\" x=\"5\" y=\"5\" width=\"10\" height=\"10\" fill=\"red\"/></svg>",
        warnings);
    EXPECT_THAT(parsed, NoParseError());
    return std::move(parsed.result());
  }

  svg::SVGDocument document_;
  svg::Renderer renderer_{{.threading = svg::RendererThreading::Serial}};
  RenderWorker worker_{{.mode = RenderThreadMode::Inline}};
  std::uint64_t version_ = 0;
};

/// Matches a raster viewport with the values of \p expected.
testing::Matcher<EditorRasterViewport> RasterViewportEq(const EditorRasterViewport& expected) {
  return testing::AllOf(
      Field("documentRect", &EditorRasterViewport::documentRect, Eq(expected.documentRect)),
      Field("outputSizePx", &EditorRasterViewport::outputSizePx, Eq(expected.outputSizePx)),
      Field("semanticCanvasSizePx", &EditorRasterViewport::semanticCanvasSizePx,
            Eq(expected.semanticCanvasSizePx)),
      Field("outputFromDocument", &EditorRasterViewport::outputFromDocument,
            TransformEq(expected.outputFromDocument)));
}

/// Expects \p actual to have the pixels and raster viewport that \p expected renders.
void ExpectRendersLike(const RenderResult& actual, WorkerPlayback& expected,
                       const EditorRasterViewport& viewport, std::string_view label) {
  const RenderResult reference = expected.render(viewport);
  EXPECT_THAT(actual.rasterViewport, RasterViewportEq(reference.rasterViewport));
  tests::CompareBitmapToBitmap(actual.bitmap, reference.bitmap, label,
                               tests::PixelmatchIdentityParams());
}

/// Expects \p actual to show the artwork of a document whose viewBox is always \p viewBox.
void ExpectShowsViewBox(const RenderResult& actual, const std::string& viewBox,
                        const EditorRasterViewport& viewport, std::string_view label) {
  WorkerPlayback expected("viewBox=\"" + viewBox + "\"", "");
  ExpectRendersLike(actual, expected, viewport, label);
}

/// The raster viewports to cover: one the editor supplies, and the worker's default.
struct ViewportCase {
  std::string label;
  EditorRasterViewport viewport;
};

std::vector<ViewportCase> ViewportCases() {
  return {{"explicit_viewport", WorkerPlayback::DocumentUnits()}, {"default_viewport", {}}};
}

constexpr std::string_view kSetViewBox =
    "<set attributeName=\"viewBox\" to=\"0 0 20 20\" begin=\"1s\" dur=\"4s\"/>";

/// The first render after an animation changes the viewBox already uses the new one, and prepares
/// the document once.
TEST(RenderWorkerInlineTests, FirstRenderUsesTheViewBoxOfItsTime) {
  for (const ViewportCase& testCase : ViewportCases()) {
    SCOPED_TRACE(testCase.label);
    WorkerPlayback playback("viewBox=\"0 0 40 40\"", std::string(kSetViewBox));
    const auto verifyFirstRenderAt = [&](double time, const std::string& viewBox) {
      SCOPED_TRACE(time);
      playback.document().setTime(time);
      const std::uint64_t before = playback.preparations();
      const std::string label = testCase.label + "_" + std::to_string(static_cast<int>(time));
      const RenderResult first = playback.render(testCase.viewport);
      EXPECT_THAT(playback.preparations() - before, Eq(1u));
      ExpectShowsViewBox(first, viewBox, testCase.viewport, "first_render_" + label);
      tests::CompareBitmapToBitmap(playback.render(testCase.viewport).bitmap, first.bitmap,
                                   "second_render_" + label, tests::PixelmatchIdentityParams());
      EXPECT_THAT(playback.preparations() - before, Eq(1u));
    };
    verifyFirstRenderAt(0.0, "0 0 40 40");
    verifyFirstRenderAt(2.0, "0 0 20 20");
    verifyFirstRenderAt(6.0, "0 0 40 40");
  }
}

/// The first render after the time or the current view changes uses the viewBox of the view, no
/// matter if an animation changes the root's viewBox or the view's.
TEST(RenderWorkerInlineTests, FirstRenderUsesTheViewBoxOfTheCurrentView) {
  /// All views refer to string literals.
  struct Step {
    std::string_view label;
    std::function<void(svg::SVGDocument&)> apply;
    std::string_view viewBox;
  };
  const Step steps[] = {
      {"fixed_view", [](svg::SVGDocument& document) { document.setCurrentView("fixed"); },
       "0 0 30 30"},
      {"fixed_view_animated_root", [](svg::SVGDocument& document) { document.setTime(2.0); },
       "0 0 30 30"},
      {"animated_view", [](svg::SVGDocument& document) { document.setCurrentView("animated"); },
       "0 0 25 25"},
      {"animated_view_before", [](svg::SVGDocument& document) { document.setTime(0.0); },
       "0 0 40 40"},
      {"animated_view_after", [](svg::SVGDocument& document) { document.setTime(2.0); },
       "0 0 25 25"},
      {"no_view", [](svg::SVGDocument& document) { document.clearCurrentView(); }, "0 0 20 20"},
  };
  for (const ViewportCase& testCase : ViewportCases()) {
    SCOPED_TRACE(testCase.label);
    WorkerPlayback playback("viewBox=\"0 0 40 40\"",
                            std::string(kSetViewBox) +
                                "<view id=\"fixed\" viewBox=\"0 0 30 30\"/>"
                                "<view id=\"animated\" viewBox=\"0 0 40 40\">"
                                "<set attributeName=\"viewBox\" to=\"0 0 25 25\" begin=\"1s\"/>"
                                "</view>");
    for (const Step& step : steps) {
      SCOPED_TRACE(step.label);
      step.apply(playback.document());
      const RenderResult first = playback.render(testCase.viewport);
      WorkerPlayback expected("viewBox=\"" + std::string(step.viewBox) + "\"", "");
      const RenderResult reference = expected.render(testCase.viewport);
      EXPECT_THAT(first.rasterViewport, RasterViewportEq(reference.rasterViewport));
      tests::CompareBitmapToBitmap(first.bitmap, reference.bitmap,
                                   "first_render_" + std::string(step.label) + "_" + testCase.label,
                                   tests::PixelmatchIdentityParams());
    }
  }
}

/// Without an explicit viewport, the first render after the root width changes has the new size.
TEST(RenderWorkerInlineTests, FirstRenderUsesTheRootWidthOfItsTime) {
  WorkerPlayback playback("viewBox=\"0 0 40 40\"",
                          "<set attributeName=\"width\" to=\"80\" begin=\"1s\" dur=\"4s\"/>");
  const auto verifyFirstRenderAt = [&](double time, int width) {
    SCOPED_TRACE(time);
    playback.document().setTime(time);
    WorkerPlayback expected("viewBox=\"0 0 40 40\"", "", width);
    ExpectRendersLike(playback.render({}), expected, {},
                      "root_width_" + std::to_string(static_cast<int>(time)));
  };
  verifyFirstRenderAt(0.0, 40);
  verifyFirstRenderAt(2.0, 80);
  verifyFirstRenderAt(6.0, 40);
}

/// Every frame of a continuous animation matches a document that always has that viewBox.
TEST(RenderWorkerInlineTests, EveryFrameOfAContinuousViewBoxAnimationIsPlaced) {
  for (const ViewportCase& testCase : ViewportCases()) {
    SCOPED_TRACE(testCase.label);
    WorkerPlayback playback("viewBox=\"0 0 40 40\"",
                            "<animate attributeName=\"viewBox\" from=\"0 0 40 40\" "
                            "to=\"0 0 20 20\" dur=\"4s\"/>");
    for (int step = 1; step < 8; ++step) {
      SCOPED_TRACE(step);
      playback.document().setTime(step * 0.5);
      const std::string size = std::to_string(40.0 - step * 2.5);
      ExpectShowsViewBox(playback.render(testCase.viewport), "0 0 " + size + " " + size,
                         testCase.viewport,
                         "continuous_" + testCase.label + "_" + std::to_string(step));
    }
  }
}

/// A document opened in the middle of its animation is placed by its first render.
TEST(RenderWorkerInlineTests, FirstRenderOfADocumentUsesTheAnimatedViewBox) {
  for (const ViewportCase& testCase : ViewportCases()) {
    SCOPED_TRACE(testCase.label);
    WorkerPlayback playback("viewBox=\"0 0 40 40\"", std::string(kSetViewBox));
    playback.document().setTime(2.0);
    ExpectShowsViewBox(playback.render(testCase.viewport), "0 0 20 20", testCase.viewport,
                       "opened_" + testCase.label);
    EXPECT_THAT(playback.preparations(), Eq(1u));
  }
}

/// Edits at a fixed time also change the presented viewBox: one to the animation, and one to the
/// root, which puts the authored viewBox back until the next preparation.
TEST(RenderWorkerInlineTests, FirstRenderAfterAnEditUsesTheAnimatedViewBox) {
  for (const ViewportCase& testCase : ViewportCases()) {
    SCOPED_TRACE(testCase.label);
    WorkerPlayback playback("viewBox=\"0 0 40 40\"", std::string(kSetViewBox));
    playback.document().setTime(2.0);
    playback.render(testCase.viewport);

    auto animation = playback.document().querySelector("set");
    ASSERT_THAT(animation, Optional(testing::_));
    animation->setAttribute("to", "0 0 10 10");
    ExpectShowsViewBox(playback.render(testCase.viewport), "0 0 10 10", testCase.viewport,
                       "edited_animation_" + testCase.label);

    playback.document().svgElement().setAttribute("viewBox", "0 0 80 80");
    ExpectShowsViewBox(playback.render(testCase.viewport), "0 0 10 10", testCase.viewport,
                       "edited_root_" + testCase.label);
  }
}

/// Deleting the only animation puts the authored viewBox back in the next render.
TEST(RenderWorkerInlineTests, FirstRenderAfterDeletingTheAnimationUsesTheAuthoredViewBox) {
  for (const ViewportCase& testCase : ViewportCases()) {
    SCOPED_TRACE(testCase.label);
    WorkerPlayback playback("viewBox=\"0 0 40 40\"", std::string(kSetViewBox));
    playback.document().setTime(2.0);
    playback.render(testCase.viewport);
    {
      // The handle keeps the removed element's components alive, so drop it before rendering.
      auto animation = playback.document().querySelector("set");
      ASSERT_THAT(animation, Optional(testing::_));
      animation->remove();
    }
    ExpectShowsViewBox(playback.render(testCase.viewport), "0 0 40 40", testCase.viewport,
                       "deleted_animation_" + testCase.label);
  }
}

/// Dragging artwork in an animated document still moves the cached layer without preparing.
TEST(RenderWorkerInlineTests, DraggingInAnAnimatedDocumentDoesNotPrepare) {
  WorkerPlayback playback("viewBox=\"0 0 40 40\"", std::string(kSetViewBox));
  playback.document().setTime(2.0);
  auto target = playback.document().querySelector("#target");
  ASSERT_THAT(target, Optional(testing::_));
  const RenderRequest::DragPreview drag{
      .entity = target->unsafeEntityHandle().entity(),
      .interactionKind = svg::compositor::InteractionHint::ActiveDrag,
  };
  playback.render(WorkerPlayback::DocumentUnits(), drag);

  const std::uint64_t before = playback.preparations();
  target->cast<svg::SVGGraphicsElement>().setTransform(Transform2d::Translate(Vector2d(3.0, 2.0)));
  playback.render(WorkerPlayback::DocumentUnits(), drag);
  EXPECT_THAT(playback.preparations(), Eq(before));
}

/// A new time that moves the viewBox and changes a referenced GIF's frame is prepared once, even
/// when the GIF is drawn directly as well.
TEST(RenderWorkerInlineTests, ReferencedAnimatedImageAddsNoPreparation) {
  svg::GifEncoder encoder({.width = 2, .height = 2, .loopCount = 0});
  for (const std::uint8_t shade : {std::uint8_t{0}, std::uint8_t{200}}) {
    std::vector<std::uint8_t> frame(16, shade);
    for (std::size_t alpha = 3; alpha < frame.size(); alpha += 4) {
      frame[alpha] = 255;
    }
    ASSERT_TRUE(encoder.addFrame(frame, 0, /*delayCentiseconds=*/100));
  }
  const std::string image =
      "<image id=\"gif\" width=\"2\" height=\"2\" href=\"data:image/gif;base64," +
      EncodeBase64Data(encoder.finish()) + "\"/>";
  const auto patternOf = [](const std::string& content) {
    return "<pattern id=\"p\" width=\"2\" height=\"2\" patternUnits=\"userSpaceOnUse\">" + content +
           "</pattern><rect x=\"15\" width=\"5\" height=\"5\" fill=\"url(#p)\"/>";
  };
  struct Case {
    std::string label;
    std::string markup;
  };
  for (const Case& testCase :
       {Case{"pattern_only", patternOf(image)},
        Case{"direct_and_pattern", image + patternOf("<use href=\"#gif\"/>")},
        Case{"direct_and_use", image + "<use href=\"#gif\" x=\"15\"/>"},
        Case{"direct_and_filter",
             image + "<filter id=\"f\"><feImage href=\"#gif\"/></filter>"
                     "<rect x=\"15\" width=\"5\" height=\"5\" filter=\"url(#f)\"/>"}}) {
    SCOPED_TRACE(testCase.label);
    const std::string children = std::string(kSetViewBox) + testCase.markup;
    WorkerPlayback playback("viewBox=\"0 0 40 40\"", children);
    playback.document().setTime(0.0);
    playback.render(WorkerPlayback::DocumentUnits());

    playback.document().setTime(1.5);
    const std::uint64_t before = playback.preparations();
    const RenderResult frame = playback.render(WorkerPlayback::DocumentUnits());
    EXPECT_THAT(playback.preparations() - before, Eq(1u));

    WorkerPlayback opened("viewBox=\"0 0 40 40\"", children);
    opened.document().setTime(1.5);
    ExpectRendersLike(frame, opened, WorkerPlayback::DocumentUnits(),
                      "referenced_gif_" + testCase.label);
  }
}

/// A looping GIF of twelve 0.1 s frames, each a different color in the first pixel of a 2048x2048
/// canvas. The canvas is large enough that one draw cannot decode all frames. A comment pads the
/// file, because the loader limits decoded bytes per encoded byte.
std::vector<std::uint8_t> SlowGif() {
  constexpr int kFrameCount = 12;
  std::vector<std::uint8_t> bytes = {'G', 'I', 'F', '8', '9', 'a', 0, 8, 0, 8, 0x83, 0, 0};
  for (int i = 0; i < 16; ++i) {
    const auto shade = static_cast<std::uint8_t>(i * 16);
    bytes.insert(bytes.end(), {shade, static_cast<std::uint8_t>(255 - shade), 128});
  }
  bytes.insert(bytes.end(), {0x21, 0xFF, 11,  'N', 'E', 'T', 'S', 'C', 'A',  'P', 'E',
                             '2',  '.',  '0', 3,   1,   0,   0,   0,   0x21, 0xFE});
  for (int block = 0; block < 200; ++block) {
    bytes.insert(bytes.end(), 256, 0xFF);  // A 255-byte sub-block after its size byte.
  }
  bytes.push_back(0);
  for (int i = 0; i < kFrameCount; ++i) {
    // The 5-bit codes for clear, the color index and end.
    const int codes = 16 | (i << 5) | (17 << 10);
    const auto low = static_cast<std::uint8_t>(codes & 0xFF);
    const auto high = static_cast<std::uint8_t>(codes >> 8);
    bytes.insert(bytes.end(), {0x21, 0xF9, 4, 0, 10, 0, 0, 0, 0x2C, 0,    0, 0,
                               0,    1,    0, 1, 0,  0, 4, 2, low,  high, 0});
  }
  bytes.push_back(0x3B);
  return bytes;
}

/// The color of the output pixel at \p x, \p y.
std::vector<int> PixelAt(const svg::RendererBitmap& bitmap, int x, int y) {
  const std::size_t offset =
      static_cast<std::size_t>(y) * bitmap.rowBytes + static_cast<std::size_t>(x) * 4u;
  if (bitmap.pixels.size() < offset + 4u) {
    ADD_FAILURE() << "no pixel at " << x << ", " << y;
    return {};
  }
  return {bitmap.pixels.begin() + static_cast<std::ptrdiff_t>(offset),
          bitmap.pixels.begin() + static_cast<std::ptrdiff_t>(offset + 4u)};
}

/// While a GIF is behind its time, a `<use>` copy in another layer shows the same frame as the
/// image, including in the render after an edit to the root.
TEST(RenderWorkerInlineTests, UseCopyOfALateGifShowsTheFrameOfTheImage) {
  WorkerPlayback playback(
      "viewBox=\"0 0 40 40\"",
      "<set attributeName=\"viewBox\" to=\"0 0 20 20\" begin=\"100s\"/>"
      "<image id=\"gif\" width=\"20480\" height=\"20480\" href=\"data:image/gif;base64," +
          EncodeBase64Data(SlowGif()) +
          "\"/><rect id=\"between\" y=\"30\" width=\"10\" height=\"10\" fill=\"blue\"/>"
          "<use href=\"#gif\" x=\"20\"/>");
  const auto between = playback.document().querySelector("#between");
  ASSERT_THAT(between, Optional(testing::_));
  const RenderRequest::DragPreview selected{
      .entity = between->unsafeEntityHandle().entity(),
      .interactionKind = svg::compositor::InteractionHint::Selection,
  };
  const auto renderedImage = [&](std::string_view label) {
    SCOPED_TRACE(label);
    const RenderResult result = playback.render(WorkerPlayback::DocumentUnits(), selected);
    const std::vector<int> image = PixelAt(result.bitmap, 2, 2);
    EXPECT_THAT(PixelAt(result.bitmap, 22, 2), Eq(image));
    return image;
  };
  renderedImage("first");
  renderedImage("settled");
  playback.document().setTime(1.15);
  const std::vector<int> late = renderedImage("late");
  playback.document().svgElement().setAttribute("overflow", "visible");
  EXPECT_THAT(renderedImage("edited"), testing::Ne(late)) << "the GIF was not behind its time";
  renderedImage("after");
}

/// A canvas size that switches a media rule for the root size, and an animated viewBox: the first
/// render after either changes uses both, and prepares the document once.
TEST(RenderWorkerInlineTests, FirstRenderUsesTheRootSizeOfAMediaRuleAndTheAnimatedViewBox) {
  WorkerPlayback playback("viewBox=\"0 0 40 40\"",
                          "<style>@media (min-width: 100px) { svg { width: 80px } }</style>" +
                              std::string(kSetViewBox));
  struct Step {
    std::string label;
    double time;
    Vector2i canvasSize;
    std::string viewBox;
    int width;
  };
  const Step steps[] = {
      {"narrow", 0.0, Vector2i(40, 40), "0 0 40 40", 40},
      {"wide", 0.0, Vector2i(120, 60), "0 0 40 40", 80},
      {"narrow_animated", 2.0, Vector2i(40, 40), "0 0 20 20", 40},
      {"wide_animated", 2.0, Vector2i(120, 60), "0 0 20 20", 80},
      {"wide_ended", 6.0, Vector2i(120, 60), "0 0 40 40", 80},
  };
  for (const Step& step : steps) {
    SCOPED_TRACE(step.label);
    playback.document().setTime(step.time);
    playback.document().setCanvasSize(step.canvasSize.x, step.canvasSize.y);
    WorkerPlayback expected("viewBox=\"" + step.viewBox + "\"", "", step.width);
    expected.document().setCanvasSize(step.canvasSize.x, step.canvasSize.y);

    const std::uint64_t before = playback.preparations();
    ExpectRendersLike(playback.render({}), expected, {}, "media_root_size_" + step.label);
    EXPECT_THAT(playback.preparations() - before, Eq(1u));
  }
}

/// A change of the media settings redraws promoted layers and the content around them, also when
/// only the document inside an image depends on the settings. Such an image is never a layer of its
/// own, so that case has one image on each side of a layer in paint order.
TEST(RenderWorkerInlineTests, MediaSettingsRedrawPromotedLayers) {
  constexpr std::string_view kThemedImage =
      "<svg xmlns='http://www.w3.org/2000/svg' width='10' height='10'><style>rect { fill: red } "
      "@media (prefers-color-scheme: dark) { rect { fill: lime } }</style>"
      "<rect width='10' height='10'/></svg>";
  const std::string imageHref =
      "href=\"data:image/svg+xml;base64," +
      EncodeBase64Data(std::vector<std::uint8_t>(kThemedImage.begin(), kThemedImage.end())) +
      "\"/>";
  struct Case {
    std::string label;
    std::string children;  //!< Themed content at 20,5 and 20,20, and a layer `#promoted`.
  };
  const Case cases[] = {
      {"own_rules",
       "<style>.themed { fill: red } "
       "@media (prefers-color-scheme: dark) { .themed { fill: lime } }</style>"
       "<rect class=\"themed\" x=\"20\" y=\"5\" width=\"10\" height=\"10\"/>"
       "<rect id=\"promoted\" class=\"themed\" x=\"20\" y=\"20\" width=\"10\" height=\"10\"/>"},
      {"image_rules", "<image x=\"20\" y=\"5\" width=\"10\" height=\"10\" " + imageHref +
                          "<rect id=\"promoted\" x=\"5\" y=\"20\" width=\"10\" height=\"10\"/>"
                          "<image x=\"20\" y=\"20\" width=\"10\" height=\"10\" " +
                          imageHref},
  };
  for (const Case& testCase : cases) {
    for (const auto kind : {svg::compositor::InteractionHint::Selection,
                            svg::compositor::InteractionHint::ActiveDrag}) {
      const std::string label =
          testCase.label +
          (kind == svg::compositor::InteractionHint::Selection ? "_selection" : "_drag");
      SCOPED_TRACE(label);
      WorkerPlayback playback("viewBox=\"0 0 40 40\"", testCase.children);
      const auto promoted = playback.document().querySelector("#promoted");
      ASSERT_THAT(promoted, Optional(testing::_));
      const Entity entity = promoted->unsafeEntityHandle().entity();

      const auto verifyScheme = [&](css::ColorScheme scheme, const std::vector<int>& color,
                                    const std::string& step) {
        SCOPED_TRACE(step);
        playback.document().setMediaSettings({.colorScheme = scheme});
        const RenderResult result =
            playback.render(WorkerPlayback::DocumentUnits(),
                            RenderRequest::DragPreview{.entity = entity, .interactionKind = kind});
        ASSERT_THAT(result.compositedPreview, Optional(testing::_));
        EXPECT_THAT(result.compositedPreview->tiles,
                    testing::Contains(Field(
                        "layerEntity", &RenderResult::CompositedTile::layerEntity, Eq(entity))));
        EXPECT_THAT(PixelAt(result.bitmap, 25, 25), Eq(color));
        EXPECT_THAT(PixelAt(result.bitmap, 25, 10), Eq(color));

        WorkerPlayback expected("viewBox=\"0 0 40 40\"", testCase.children);
        expected.document().setMediaSettings({.colorScheme = scheme});
        ExpectRendersLike(result, expected, WorkerPlayback::DocumentUnits(),
                          "media_settings_" + label + "_" + step);
      };
      verifyScheme(css::ColorScheme::Light, {255, 0, 0, 255}, "light");
      verifyScheme(css::ColorScheme::Dark, {0, 255, 0, 255}, "dark");
      verifyScheme(css::ColorScheme::Light, {255, 0, 0, 255}, "light_again");
    }
  }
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
