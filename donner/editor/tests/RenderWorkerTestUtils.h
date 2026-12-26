#pragma once
/// @file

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
#include "donner/editor/RenderWorker.h"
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

inline void PrintTo(const CompositorController::FastPathCounters& counters, std::ostream* os) {
  *os << "FastPathCounters{fastPathFrames=" << counters.fastPathFrames
      << ", slowPathFramesWithDirty=" << counters.slowPathFramesWithDirty
      << ", noDirtyFrames=" << counters.noDirtyFrames
      << ", segmentResyncRebuilds=" << counters.segmentResyncRebuilds
      << ", paintOrderSnapshots=" << counters.paintOrderSnapshots << "}";
}

}  // namespace donner::svg::compositor

namespace donner::editor {

inline void PrintTo(const Vector2d& vector, std::ostream* os) {
  *os << "Vector2d{x=" << vector.x << ", y=" << vector.y << "}";
}

namespace render_worker_test_support {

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

inline svg::SVGDocument ParseFullSvgDocument(std::string_view source) {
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

inline std::string RenderThreadModeName(const ::testing::TestParamInfo<RenderThreadMode>& info) {
  return info.param == RenderThreadMode::Dedicated ? "Dedicated" : "Inline";
}

inline bool IsGraphicsElement(const svg::SVGElement& element) {
  return element.withReadAccess([&element](svg::DocumentReadAccess&, EntityHandle) {
    return element.isa<svg::SVGGraphicsElement>();
  });
}

inline svg::SVGGraphicsElement AsGraphicsElement(const svg::SVGElement& element) {
  return element.withReadAccess([&element](svg::DocumentReadAccess&, EntityHandle) {
    return element.cast<svg::SVGGraphicsElement>();
  });
}

inline void SetGraphicsElementTranslation(const svg::SVGElement& element, Vector2d translation) {
  element.withWriteAccess([&element, translation](svg::DocumentWriteAccess&, EntityHandle) {
    element.cast<svg::SVGGraphicsElement>().setTransform(Transform2d::Translate(translation));
  });
}

inline auto Vector2dNear(Vector2d expected, double tolerance) {
  return AllOf(Field("x", &Vector2d::x, DoubleNear(expected.x, tolerance)),
               Field("y", &Vector2d::y, DoubleNear(expected.y, tolerance)));
}

inline Vector2d TransformTranslation(const Transform2d& transform) {
  return Vector2d(transform.data[4], transform.data[5]);
}

inline Entity SelectedGraphicsEntity(EditorApp& app) {
  if (!app.selectedElement().has_value() || !IsGraphicsElement(*app.selectedElement())) {
    return entt::null;
  }

  return app.selectedElement()->entity();
}

inline bool HasPresentationPayload(const RenderResult::CompositedTile& tile) {
  return !tile.bitmap.empty() || tile.textureSnapshot != nullptr;
}

inline svg::RendererBitmap MaterializeTileBitmap(const RenderResult::CompositedTile& tile) {
  if (!tile.bitmap.empty()) {
    return tile.bitmap;
  }
  return tile.textureSnapshot ? tile.textureSnapshot->takeSnapshot() : svg::RendererBitmap{};
}

inline bool TileCoversDocPoint(const RenderResult::CompositedTile& tile, const Vector2d& point) {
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
inline std::optional<RenderResult> WaitForRenderResult(RenderWorker& renderWorker) {
  return PollForResult([&] { return renderWorker.pollResult(); });
}

/// Consumes the coordinator's worker results until its worker is idle, as the editor's frame loop
/// does, under the shared stall guard. @return Whether the worker went idle.
inline bool DrainCoordinator(RenderCoordinator& coordinator, EditorApp& app,
                             const ViewportState& viewport, GlTextureCache& textures) {
  return PollUntil([&] { coordinator.pollRenderResult(app, viewport, textures); },
                   [&] { return !coordinator.renderWorker().isBusy(); });
}

inline std::string DescribeCompositeSegments(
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
inline EditorRasterViewport SplashDonnerHighZoomRasterViewport(
    Vector2d panDocPoint = Vector2d(302.0, 390.0), double devicePixelRatio = 0.25) {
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

/// Returns materialized full-frame pixels for a render result: the explicit CPU snapshot when
/// available, otherwise the payload of a single compositor tile that covers the frame.
inline svg::RendererBitmap FullCanvasPixels(const RenderResult& result) {
  if (!result.bitmap.empty()) {
    return result.bitmap;
  }
  if (result.compositedPreview.has_value() && result.compositedPreview->tiles.size() == 1) {
    return MaterializeTileBitmap(result.compositedPreview->tiles.front());
  }
  return {};
}

inline bool ContainsFullCanvasTile(const RenderResult& result) {
  return result.compositedPreview.has_value() &&
         std::ranges::any_of(
             result.compositedPreview->tiles,
             [](const RenderResult::CompositedTile& tile) { return tile.id == "full-canvas"; });
}

inline const RenderResult::CompositedTile* FindLayerTile(const RenderResult& result,
                                                         Entity entity) {
  if (!result.compositedPreview.has_value()) {
    return nullptr;
  }
  const auto it = std::ranges::find_if(
      result.compositedPreview->tiles, [entity](const RenderResult::CompositedTile& tile) {
        return tile.kind == RenderResult::CompositedTile::Kind::Layer && tile.layerEntity == entity;
      });
  return it == result.compositedPreview->tiles.end() ? nullptr : &*it;
}

constexpr bool kRenderWorkerWallclockTestsEnabled =
#ifdef DONNER_RENDER_WORKER_WALLCLOCK_TESTS
    true;
#else
    false;
#endif

}  // namespace render_worker_test_support

using render_worker_test_support::AsGraphicsElement;
using render_worker_test_support::ContainsFullCanvasTile;
using render_worker_test_support::DescribeCompositeSegments;
using render_worker_test_support::DrainCoordinator;
using render_worker_test_support::FindLayerTile;
using render_worker_test_support::FullCanvasPixels;
using render_worker_test_support::HasPresentationPayload;
using render_worker_test_support::IsGraphicsElement;
using render_worker_test_support::kRenderWorkerWallclockTestsEnabled;
using render_worker_test_support::MaterializeTileBitmap;
using render_worker_test_support::ParseFullSvgDocument;
using render_worker_test_support::RenderThreadModeName;
using render_worker_test_support::RenderWorkerModeTest;
using render_worker_test_support::SelectedGraphicsEntity;
using render_worker_test_support::SetGraphicsElementTranslation;
using render_worker_test_support::SplashDonnerHighZoomRasterViewport;
using render_worker_test_support::TileCoversDocPoint;
using render_worker_test_support::TransformTranslation;
using render_worker_test_support::Vector2dNear;
using render_worker_test_support::WaitForRenderResult;

}  // namespace donner::editor
