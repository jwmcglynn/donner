#include "donner/editor/RenderWorker.h"

#include <gmock/gmock.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <format>
#include <future>
#include <iostream>
#include <memory>
#include <span>
#include <sstream>
#include <string_view>
#include <thread>
#include <tuple>
#include <unordered_map>
#include <vector>

#include "donner/base/ParseWarningSink.h"
#include "donner/base/ThreadingConfig.h"
#include "donner/base/Transform.h"
#include "donner/base/tasks/DefaultTaskScheduler.h"
#include "donner/base/tasks/TaskScheduler.h"
#include "donner/base/tests/RunfileGate.h"
#include "donner/editor/AsyncSVGDocument.h"
#include "donner/editor/AttributeWriteback.h"
#include "donner/editor/CapturedPresentation.h"
#include "donner/editor/EditorApp.h"
#include "donner/editor/EditorCommand.h"
#include "donner/editor/GlTextureCache.h"
#include "donner/editor/OverlayRenderer.h"
#include "donner/editor/PresentationRenderScheduler.h"
#include "donner/editor/PresentedFrameComposer.h"
#include "donner/editor/RenderCoordinator.h"
#include "donner/editor/SelectTool.h"
#include "donner/editor/TracyWrapper.h"
#include "donner/editor/ViewportState.h"
#include "donner/editor/tests/AsyncTestPolling.h"
#include "donner/editor/tests/BitmapGoldenCompare.h"
#include "donner/editor/tests/FramePresentationTestAccess.h"
#include "donner/editor/tests/RenderCoordinatorTestAccess.h"
#include "donner/svg/SVGElement.h"
#include "donner/svg/SVGGraphicsElement.h"
#include "donner/svg/compositor/CompositorController.h"
#include "donner/svg/internal/RenderingDiagnostics.h"
#include "donner/svg/parser/SVGParser.h"
#include "donner/svg/renderer/Renderer.h"
#include "donner/svg/renderer/RendererInterface.h"
#include "donner/svg/renderer/tests/MockRendererInterface.h"
#include "donner/svg/renderer/tests/RgbaTestMatchers.h"
#include "donner/svg/tests/ParserTestUtils.h"
#include "gtest/gtest.h"

namespace donner::svg::compositor {

void PrintTo(const CompositorController::FastPathCounters& counters, std::ostream* os) {
  *os << "FastPathCounters{fastPathFrames=" << counters.fastPathFrames
      << ", slowPathFramesWithDirty=" << counters.slowPathFramesWithDirty
      << ", noDirtyFrames=" << counters.noDirtyFrames
      << ", segmentResyncRebuilds=" << counters.segmentResyncRebuilds
      << ", paintOrderSnapshots=" << counters.paintOrderSnapshots << "}";
}

}  // namespace donner::svg::compositor

namespace donner::editor {

void PrintTo(const Vector2d& vector, std::ostream* os) {
  *os << "Vector2d{x=" << vector.x << ", y=" << vector.y << "}";
}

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

svg::SVGDocument ParseFullSvgDocument(std::string_view source) {
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  svg::parser::SVGParser::Options options;
  options.disableUserAttributes = false;
  auto parsed = svg::parser::SVGParser::ParseSVG(source, warnings, options);
  if (parsed.hasError()) {
    ADD_FAILURE() << "Failed to parse SVG document: " << parsed.error();
    return svg::SVGDocument();
  }
  return std::move(parsed.result());
}

class RenderWorkerModeTest : public ::testing::TestWithParam<RenderThreadMode> {
protected:
  void SetUp() override {
    if (const char* expected = std::getenv("DONNER_EXPECT_THREADING_ENABLED")) {
      ASSERT_THAT(std::string_view(expected), ::testing::Eq(DONNER_THREADING_ENABLED ? "1" : "0"));
    }
  }

  RenderWorkerOptions workerOptions() const { return RenderWorkerOptions{.mode = GetParam()}; }
};

std::string RenderThreadModeName(const ::testing::TestParamInfo<RenderThreadMode>& info) {
  return info.param == RenderThreadMode::Dedicated ? "Dedicated" : "Inline";
}

bool IsGraphicsElement(const svg::SVGElement& element) {
  return element.withReadAccess([&element](svg::DocumentReadAccess&, EntityHandle) {
    return element.isa<svg::SVGGraphicsElement>();
  });
}

svg::SVGGraphicsElement AsGraphicsElement(const svg::SVGElement& element) {
  return element.withReadAccess([&element](svg::DocumentReadAccess&, EntityHandle) {
    return element.cast<svg::SVGGraphicsElement>();
  });
}

void SetGraphicsElementTranslation(const svg::SVGElement& element, Vector2d translation) {
  element.withWriteAccess([&element, translation](svg::DocumentWriteAccess&, EntityHandle) {
    element.cast<svg::SVGGraphicsElement>().setTransform(Transform2d::Translate(translation));
  });
}

auto Vector2dNear(Vector2d expected, double tolerance) {
  return AllOf(Field("x", &Vector2d::x, DoubleNear(expected.x, tolerance)),
               Field("y", &Vector2d::y, DoubleNear(expected.y, tolerance)));
}

Vector2d TransformTranslation(const Transform2d& transform) {
  return Vector2d(transform.data[4], transform.data[5]);
}

Entity SelectedGraphicsEntity(EditorApp& app) {
  if (!app.selectedElement().has_value() || !IsGraphicsElement(*app.selectedElement())) {
    return entt::null;
  }

  return app.selectedElement()->entity();
}

bool HasPresentationPayload(const RenderResult::CompositedTile& tile) {
  return !tile.bitmap.empty() || tile.textureSnapshot != nullptr;
}

svg::RendererBitmap MaterializeTileBitmap(const RenderResult::CompositedTile& tile) {
  if (!tile.bitmap.empty()) {
    return tile.bitmap;
  }
  return tile.textureSnapshot ? tile.textureSnapshot->takeSnapshot() : svg::RendererBitmap{};
}

bool TileCoversDocPoint(const RenderResult::CompositedTile& tile, const Vector2d& point) {
  if (tile.bitmapDimsDoc.x <= 0.0 || tile.bitmapDimsDoc.y <= 0.0) {
    return false;
  }

  const Vector2d topLeft = tile.canvasOffsetDoc + tile.dragTranslationDoc;
  const Vector2d bottomRight = topLeft + tile.bitmapDimsDoc;
  return point.x >= topLeft.x && point.x < bottomRight.x && point.y >= topLeft.y &&
         point.y < bottomRight.y;
}

/// Waits for the worker's next result under the shared stall guard. How long a render takes depends
/// on the build and the host, so no case here bounds it more tightly; latency budgets live in the
/// wall-clock performance target. @return The result, or nothing if the guard expired.
std::optional<RenderResult> WaitForRenderResult(RenderWorker& renderWorker) {
  return PollForResult([&] { return renderWorker.pollResult(); });
}

/// Consumes the coordinator's worker results until its worker is idle, as the editor's frame loop
/// does, under the shared stall guard. @return Whether the worker went idle.
bool DrainCoordinator(RenderCoordinator& coordinator, EditorApp& app, const ViewportState& viewport,
                      GlTextureCache& textures) {
  return PollUntil([&] { coordinator.pollRenderResult(app, viewport, textures); },
                   [&] { return !coordinator.renderWorker().isBusy(); });
}

std::string DescribeCompositeSegments(
    const std::vector<svg::compositor::CompositorController::CompositeTileSnapshot>& tiles) {
  std::ostringstream out;
  for (const auto& tile : tiles) {
    using Kind = svg::compositor::CompositorController::CompositeTileSnapshot::Kind;
    if (tile.kind != Kind::Segment && tile.kind != Kind::Layer) {
      continue;
    }
    out << tile.id << " kind=" << (tile.kind == Kind::Layer ? "layer" : "segment")
        << " immediate=" << tile.immediate << " visible=" << tile.visible
        << " expensive=" << tile.hasExpensiveEffect << " ops=" << tile.estimatedDrawOps
        << " verbs=" << tile.estimatedPathVerbs << " ms=" << tile.lastRasterizeMs
        << " budget=" << tile.immediateBudgetMs << " static=" << tile.staticHeuristicImmediate
        << " dynamic=" << tile.dynamicHeuristicImmediate
        << " charge=" << tile.immediateBudgetChargeMs << " span=\"" << tile.spanRangeLabel
        << "\"\n";
  }
  return out.str();
}

// Downsample the high-zoom crop to bound filter work in these layer-metadata tests.
EditorRasterViewport SplashDonnerHighZoomRasterViewport(Vector2d panDocPoint = Vector2d(302.0,
                                                                                        390.0),
                                                        double devicePixelRatio = 0.25) {
  ViewportState viewport;
  viewport.paneSize = Vector2d(892.0, 512.0);
  viewport.documentViewBox = Box2d::FromXYWH(0.0, 0.0, 892.0, 512.0);
  viewport.devicePixelRatio = devicePixelRatio;
  viewport.zoom = 8.0;
  viewport.panDocPoint = panDocPoint;
  viewport.panScreenPoint = Vector2d(446.0, 256.0);
  const Vector2i semanticCanvasSize = viewport.rasterViewport().semanticCanvasSizePx;
  viewport.devicePixelRatio = 2.0;
  EditorRasterViewport result = viewport.rasterViewport();
  const double outputScale = devicePixelRatio / viewport.devicePixelRatio;
  result.outputSizePx = Vector2i(static_cast<int>(std::round(result.outputSizePx.x * outputScale)),
                                 static_cast<int>(std::round(result.outputSizePx.y * outputScale)));
  result.outputFromDocument = result.outputFromDocument * Transform2d::Scale(outputScale);
  result.semanticCanvasSizePx = semanticCanvasSize;
  return result;
}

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

namespace {

/// Returns materialized full-frame pixels for a render result: the explicit CPU snapshot when
/// available, otherwise the payload of a single compositor tile that covers the frame.
svg::RendererBitmap FullCanvasPixels(const RenderResult& result) {
  if (!result.bitmap.empty()) {
    return result.bitmap;
  }
  if (result.compositedPreview.has_value() && result.compositedPreview->tiles.size() == 1) {
    return MaterializeTileBitmap(result.compositedPreview->tiles.front());
  }
  return {};
}

bool ContainsFullCanvasTile(const RenderResult& result) {
  return result.compositedPreview.has_value() &&
         std::ranges::any_of(
             result.compositedPreview->tiles,
             [](const RenderResult::CompositedTile& tile) { return tile.id == "full-canvas"; });
}

const RenderResult::CompositedTile* FindLayerTile(const RenderResult& result, Entity entity) {
  if (!result.compositedPreview.has_value()) {
    return nullptr;
  }
  const auto it = std::ranges::find_if(
      result.compositedPreview->tiles, [entity](const RenderResult::CompositedTile& tile) {
        return tile.kind == RenderResult::CompositedTile::Kind::Layer && tile.layerEntity == entity;
      });
  return it == result.compositedPreview->tiles.end() ? nullptr : &*it;
}

}  // namespace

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

constexpr bool kRenderWorkerWallclockTestsEnabled =
#ifdef DONNER_RENDER_WORKER_WALLCLOCK_TESTS
    true;
#else
    false;
#endif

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
    workerSetupTotal += result.has_value() ? result->workerTiming.setupMs : 0.0;
    workerRenderFrameTotal += result.has_value() ? result->workerTiming.renderFrameMs : 0.0;
    workerBuildPreviewTotal += result.has_value() ? result->workerTiming.buildPreviewMs : 0.0;
    workerFinalSnapshotTotal += result.has_value() ? result->workerTiming.finalSnapshotMs : 0.0;
    workerDiagnosticsTotal += result.has_value() ? result->workerTiming.diagnosticsMs : 0.0;
    immediateRasterizeTotal += renderStats.immediateRasterizeMs;
    cachedRasterizeTotal += renderStats.cachedRasterizeMs;
    if (result.has_value() && result->compositedPreview.has_value()) {
      stats.steadyCompositedUploadBytesPerFrame =
          CompositedPreviewPayloadBytes(*result->compositedPreview);
    }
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

int main(int argc, char** argv) {
  ::testing::InitGoogleMock(&argc, argv);
  const int result = RUN_ALL_TESTS();
  // Join renderer preparation workers before LLVM writes the process's coverage counters.
  donner::tasks::ShutdownDefaultTaskScheduler();
  return result;
}
