#define IMGUI_DEFINE_MATH_OPERATORS
// INVARIANT: Include ImGui internals before EditorShell.h brings in imgui.h.
// clang-format off
#include "donner/editor/ImGuiInternalIncludes.h"
// clang-format on

#include "donner/editor/EditorShell.h"

#include <GLFW/glfw3.h>
#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <future>
#include <limits>
#include <memory>
#include <mutex>
#include <ostream>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "donner/base/encoding/Base64.h"
#include "donner/base/tests/BaseTestUtils.h"
#include "donner/base/tests/OptionalTestUtils.h"
#include "donner/css/Color.h"
#include "donner/editor/EditorCommand.h"
#include "donner/editor/EditorDockLayout.h"
#include "donner/editor/EditorSampleCatalog.h"
#include "donner/editor/EditorShellInternal.h"
#include "donner/editor/EditorShellPresentation.h"
#include "donner/editor/EmbeddedSvgIcon.h"
#include "donner/editor/FillStrokeWidget.h"
#include "donner/editor/ImGuiInternalIncludes.h"
#include "donner/editor/InMemoryClipboard.h"
#include "donner/editor/LayersPanel.h"
#include "donner/editor/PresentedFrameComposer.h"
#include "donner/editor/gui/EditorWindow.h"
#include "donner/editor/repro/ReplayResourceBudget.h"
#include "donner/editor/repro/ReproFile.h"
#include "donner/editor/tests/AsyncTestPolling.h"
#include "donner/editor/tests/BitmapGoldenCompare.h"
#include "donner/editor/tests/CompositorDebugPanelTestAccess.h"
#include "donner/editor/tests/ImGuiPopupTestUtils.h"
#include "donner/editor/tests/RenderCoordinatorTestAccess.h"
#include "donner/svg/SVGGeometryElement.h"
#include "donner/svg/SVGRectElement.h"
#include "donner/svg/graph/Reference.h"
#include "donner/svg/renderer/GifEncoder.h"
#include "donner/svg/renderer/Renderer.h"
#include "donner/svg/renderer/RendererImageIO.h"
#include "donner/svg/renderer/tests/RendererImageTestUtils.h"
#ifdef DONNER_EDITOR_WGPU
#include "donner/editor/gui/ImGuiRuntimeRenderer.h"
#include "donner/editor/gui/UiTextureRegistry.h"
#include "donner/svg/renderer/RendererGeode.h"
#include "donner/svg/renderer/geode/GeodeDevice.h"
#endif
#include "donner/svg/properties/PropertyRegistry.h"
#include "donner/svg/resources/FontManager.h"

namespace donner::editor {

void PrintTo(SampleThumbnailRenderOutcome outcome, std::ostream* os) {
  switch (outcome) {
    case SampleThumbnailRenderOutcome::Rendered: *os << "Rendered"; return;
    case SampleThumbnailRenderOutcome::FontsPending: *os << "FontsPending"; return;
    case SampleThumbnailRenderOutcome::ResourceLimit: *os << "ResourceLimit"; return;
    case SampleThumbnailRenderOutcome::Cancelled: *os << "Cancelled"; return;
    case SampleThumbnailRenderOutcome::ParseError: *os << "ParseError"; return;
    case SampleThumbnailRenderOutcome::RenderError: *os << "RenderError"; return;
    case SampleThumbnailRenderOutcome::RendererUnavailable: *os << "RendererUnavailable"; return;
  }
}

void PrintTo(const SampleThumbnailRenderStats& stats, std::ostream* os) {
  *os << "SampleThumbnailRenderStats{readbackCount=" << stats.readbackCount
      << ", requested=" << stats.requested << ", started=" << stats.started
      << ", completed=" << stats.completed << ", rendered=" << stats.rendered
      << ", cancelled=" << stats.cancelled
      << ", offscreenRendererCreations=" << stats.offscreenRendererCreations
      << ", offscreenRendererConstructionStarts=" << stats.offscreenRendererConstructionStarts
      << ", offscreenRendererConstructionBlocked=" << stats.offscreenRendererConstructionBlocked
      << ", foregroundHandoffWaits=" << stats.foregroundHandoffWaits
      << ", firstAttemptCompleted=" << stats.firstAttemptCompleted << ", pending=" << stats.pending
      << ", active=" << stats.active << ", resultReady=" << stats.resultReady
      << ", lastStageTimings={offscreenAcquireMs=" << stats.lastStageTimings.offscreenAcquireMs
      << ", parseMs=" << stats.lastStageTimings.parseMs
      << ", prepareMs=" << stats.lastStageTimings.prepareMs
      << ", drawMs=" << stats.lastStageTimings.drawMs
      << ", snapshotMs=" << stats.lastStageTimings.snapshotMs
      << ", cancelLatencyMs=" << stats.lastStageTimings.cancelLatencyMs << "}}";
}

TEST(EditorShellFocusProjectionTest, SelectedOnlyReplicasDropOldHoleAndKeepOwnScale) {
  const std::array<std::optional<Box2d>, 2> stationary{std::nullopt, std::nullopt};
  const std::array<Box2d, 2> presentedSelection{Box2d::FromXYWH(40, 50, 20, 20),
                                                Box2d::FromXYWH(140, 50, 40, 10)};

  const auto holes = ComposeEditingFocusBounds(stationary, presentedSelection);

  ASSERT_THAT(holes, testing::SizeIs(2));
  EXPECT_EQ(holes[0], presentedSelection[0]);
  EXPECT_EQ(holes[1], presentedSelection[1]);
  EXPECT_FALSE(holes[0].contains(Vector2d(10, 10)));
  EXPECT_NE(holes[0].size(), holes[1].size());
}

TEST(EditorShellFocusProjectionTest, HandlesBelongOnlyToActiveOccurrence) {
  const std::array bounds{Box2d::FromXYWH(10, 20, 20, 20), Box2d::FromXYWH(110, 120, 120, 120)};

  EXPECT_THAT(FocusedUseHandleBounds({}, bounds), testing::Optional(bounds.front()));
  EXPECT_THAT(FocusedUseHandleBounds(bounds, {}),
              testing::Optional(Box2d::FromXYWH(10, 20, 220, 220)));
  EXPECT_THAT(FocusedUseHandleBounds({}, {}), testing::Eq(std::nullopt));
}
namespace {

constexpr std::string_view kInitialSvg = R"svg(
<svg xmlns="http://www.w3.org/2000/svg" width="120" height="80" viewBox="0 0 120 80">
  <rect id="background" width="120" height="80" fill="#ffffff"/>
  <rect id="target" x="10" y="12" width="40" height="24" fill="#3366cc"/>
  <text id="label" x="12" y="60">Donner</text>
</svg>
)svg";

svg::RendererBitmap CropDocumentRect(const svg::RendererBitmap& bitmap,
                                     const ViewportState& viewport, double framebufferScale,
                                     const Box2d& documentRect) {
  svg::RendererBitmap crop;
  if (bitmap.empty() || !std::isfinite(framebufferScale) || framebufferScale <= 0.0) {
    return crop;
  }
  const Vector2d screenMin = viewport.documentToScreen(documentRect.topLeft);
  const Vector2d screenMax = viewport.documentToScreen(documentRect.bottomRight);
  // INVARIANT: Convert logical coordinates using the readback's actual framebuffer scale. The
  // OS window scale and viewport DPR can differ from the test framebuffer.
  const Vector2d physicalMin = screenMin * framebufferScale;
  const Vector2d physicalMax = screenMax * framebufferScale;
  if (!std::isfinite(physicalMin.x) || !std::isfinite(physicalMin.y) ||
      !std::isfinite(physicalMax.x) || !std::isfinite(physicalMax.y)) {
    return crop;
  }
  const auto clippedPixel = [](double position, int limit) {
    return static_cast<int>(std::lround(std::clamp(position, 0.0, static_cast<double>(limit))));
  };
  const int x = clippedPixel(physicalMin.x, bitmap.dimensions.x);
  const int y = clippedPixel(physicalMin.y, bitmap.dimensions.y);
  const int right = clippedPixel(physicalMax.x, bitmap.dimensions.x);
  const int bottom = clippedPixel(physicalMax.y, bitmap.dimensions.y);
  if (right <= x || bottom <= y) {
    return crop;
  }
  crop.dimensions = Vector2i(right - x, bottom - y);
  crop.rowBytes = static_cast<std::size_t>(right - x) * 4u;
  crop.alphaType = bitmap.alphaType;
  crop.pixels.resize(crop.rowBytes * static_cast<std::size_t>(bottom - y));
  for (int row = 0; row < bottom - y; ++row) {
    std::memcpy(crop.pixels.data() + static_cast<std::size_t>(row) * crop.rowBytes,
                bitmap.pixels.data() + static_cast<std::size_t>(y + row) * bitmap.rowBytes +
                    static_cast<std::size_t>(x) * 4u,
                crop.rowBytes);
  }
  return crop;
}

TEST(EditorShellTest, DocumentCropUsesEffectiveFramebufferScaleAndClipsVisibleEdges) {
  // INVARIANT: Forced 2x readback scale can coexist with either OS-reported viewport ratio.
  const std::array<std::pair<int, int>, 3> cases = {{{1, 1}, {2, 1}, {2, 2}}};
  for (const auto& [scale, reportedDpr] : cases) {
    svg::RendererBitmap framebuffer;
    framebuffer.dimensions = Vector2i(100 * scale, 80 * scale);
    framebuffer.rowBytes = static_cast<std::size_t>(framebuffer.dimensions.x) * 4u;
    framebuffer.pixels.resize(framebuffer.rowBytes * framebuffer.dimensions.y);
    for (int y = 0; y < framebuffer.dimensions.y; ++y) {
      for (int x = 0; x < framebuffer.dimensions.x; ++x) {
        const std::size_t offset = static_cast<std::size_t>(y) * framebuffer.rowBytes + x * 4u;
        framebuffer.pixels[offset] = static_cast<std::uint8_t>(x);
        framebuffer.pixels[offset + 1] = static_cast<std::uint8_t>(y);
        framebuffer.pixels[offset + 3] = 255;
      }
    }
    ViewportState viewport;
    viewport.zoom = 1.0;
    viewport.devicePixelRatio = static_cast<double>(reportedDpr);
    viewport.panScreenPoint = Vector2d(10.0, 20.0);
    const svg::RendererBitmap crop =
        CropDocumentRect(framebuffer, viewport, scale, Box2d::FromXYWH(4.0, 5.0, 3.0, 2.0));
    ASSERT_EQ(crop.dimensions, Vector2i(3 * scale, 2 * scale));
    ASSERT_FALSE(crop.empty());
    EXPECT_EQ(crop.pixels[0], 14 * scale);
    EXPECT_EQ(crop.pixels[1], 25 * scale);
    const std::size_t last = crop.pixels.size() - 4u;
    EXPECT_EQ(crop.pixels[last], 17 * scale - 1);
    EXPECT_EQ(crop.pixels[last + 1], 27 * scale - 1);

    const svg::RendererBitmap visibleBottom =
        CropDocumentRect(framebuffer, viewport, scale, Box2d::FromXYWH(4.0, 55.0, 3.0, 10.0));
    ASSERT_EQ(visibleBottom.dimensions, Vector2i(3 * scale, 5 * scale));
    EXPECT_EQ(visibleBottom.pixels[1], 75 * scale);
    EXPECT_EQ(visibleBottom.pixels[visibleBottom.pixels.size() - 3u], 80 * scale - 1);
    EXPECT_TRUE(CropDocumentRect(framebuffer, viewport, scale, Box2d::FromXYWH(4.0, 61.0, 3.0, 2.0))
                    .empty());
  }
}

constexpr std::string_view kStyledSvg = R"svg(
<svg xmlns="http://www.w3.org/2000/svg" width="120" height="80" viewBox="0 0 120 80">
  <style>
    .hit { fill: red; stroke: blue; }
  </style>
  <rect id="target" class="hit" x="10" y="12" width="40" height="24"/>
  <circle id="other" cx="80" cy="40" r="10" fill="url(#paint)"/>
  <linearGradient id="paint">
    <stop offset="0" stop-color="red"/>
  </linearGradient>
</svg>
)svg";

constexpr std::string_view kPaintSnapshotSelectionChangeSvg = R"svg(
<svg xmlns="http://www.w3.org/2000/svg" width="120" height="80" viewBox="0 0 120 80">
  <rect id="first" x="10" y="12" width="40" height="24" fill="#ff0000"/>
  <rect id="second" x="65" y="12" width="40" height="24" fill="#0000ff"/>
</svg>
)svg";

constexpr std::string_view kReferencedSvg = R"svg(
<svg xmlns="http://www.w3.org/2000/svg" width="120" height="80" viewBox="0 0 120 80">
  <defs>
    <linearGradient id="paint">
      <stop offset="0" stop-color="red"/>
    </linearGradient>
    <clipPath id="clip">
      <rect width="100" height="60"/>
    </clipPath>
  </defs>
  <rect id="target" x="10" y="12" width="40" height="24" fill="url(#paint)" clip-path="url(#clip)"/>
  <circle id="referrer" cx="80" cy="40" r="10" fill="url(#paint)"/>
</svg>
)svg";

constexpr std::string_view kPaintToolbarSvg = R"svg(
<svg xmlns="http://www.w3.org/2000/svg" width="120" height="80" viewBox="0 0 120 80">
  <defs>
    <linearGradient id="paint">
      <stop offset="0" stop-color="red"/>
    </linearGradient>
  </defs>
  <rect id="local" x="10" y="12" width="20" height="20" fill="url(#paint)" stroke="url(#paint)"/>
  <rect id="missing" x="40" y="12" width="20" height="20" fill="url(#missing)"/>
  <rect id="contextual" x="70" y="12" width="20" height="20" fill="context-fill"/>
  <rect id="styled-none-attribute" x="70" y="42" width="20" height="20"
        fill="context-stroke" style="fill: none"/>
  <rect id="external" x="10" y="42" width="20" height="20"
        fill="url(https://example.invalid/paint.svg#paint)"/>
</svg>
)svg";

constexpr std::string_view kIntrinsicSizeSvg = R"svg(
<svg xmlns="http://www.w3.org/2000/svg" width="160" height="90">
  <rect id="target" width="160" height="90"/>
</svg>
)svg";

/// Content scale every editor shell test window emulates unless a test asks for another.
///
/// The suite runs at 2x on purpose, on every platform. Without a forced scale a hidden macOS window
/// takes the main display's scale while Linux's windowless platform is always 1x, so whether HiDPI
/// was tested depended on the host's display. `EditorShell1xSmokeTest` keeps a small 1x
/// cross-section so regressions at 1x are still caught.
constexpr double kTestContentScale = 2.0;

/// Return @p options for a hidden test window that emulates @p contentScale regardless of the host
/// display.
gui::EditorWindowOptions TestWindowOptions(gui::EditorWindowOptions options,
                                           double contentScale = kTestContentScale) {
  options.visible = false;
  options.offscreen = true;
  options.offscreenContentScale = contentScale;
  return options;
}

/// Assert that @p window, created for a @p logicalSize UI, renders at @p contentScale, so a silent
/// fallback to the host display's scale fails the test instead of quietly changing what it covers.
void ExpectTestWindowScale(const gui::EditorWindow& window, const Vector2i& logicalSize,
                           double contentScale) {
  EXPECT_DOUBLE_EQ(window.displayScale(), contentScale);
  EXPECT_DOUBLE_EQ(window.contentScale().x, contentScale);
  EXPECT_EQ(window.framebufferSize(),
            Vector2i(static_cast<int>(std::lround(logicalSize.x * contentScale)),
                     static_cast<int>(std::lround(logicalSize.y * contentScale))));
}

/// Creates the hidden window that hosts a test's shells.
///
/// A window hosts at most one live EditorShell, as in the shipped editor: each shell's async
/// render worker owns the window's render device, so two live shells would use that device from
/// two threads. Tests that need several shells construct them one after another, ending each
/// shell's scope before the next shell is constructed.
gui::EditorWindow MakeHiddenWindow(double contentScale = kTestContentScale) {
  return gui::EditorWindow(TestWindowOptions(
      {
          .title = "Donner EditorShell test",
          .initialWidth = 640,
          .initialHeight = 480,
      },
      contentScale));
}

std::filesystem::path TempPathForTest(std::string_view suffix) {
  const testing::TestInfo* testInfo = testing::UnitTest::GetInstance()->current_test_info();
  const std::string testName = testInfo != nullptr ? testInfo->name() : "unknown";
  const char* testTmpDir = std::getenv("TEST_TMPDIR");
  const std::filesystem::path writableTempDirectory = testTmpDir != nullptr && testTmpDir[0] != '\0'
                                                          ? std::filesystem::path(testTmpDir)
                                                          : std::filesystem::temp_directory_path();
  return writableTempDirectory / ("donner_editor_shell_" + testName + "_" + std::string(suffix));
}

void WriteTextFile(const std::filesystem::path& path, std::string_view text) {
  std::ofstream output(path);
  ASSERT_TRUE(output.good()) << "Could not open " << path;
  output << text;
}

std::string ReadTextFile(const std::filesystem::path& path) {
  std::ifstream input(path);
  std::string result((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
  return result;
}

EditorShellOptions OptionsWithSource(std::string_view source,
                                     std::string_view path = "memory.svg") {
  EditorShellOptions options;
  options.initialSource = std::string(source);
  options.initialPath = std::string(path);
  return options;
}

}  // namespace

TEST(EditorShellInternalTest, MapsPresentationResourcesToTelemetrySamples) {
  PresentationResourceStats resources{
      .activeTileBytes = 22,
      .overviewTileBytes = 33,
      .pendingRetiredBytes = 44,
      .agedRetiredBytes = 55,
      .totalTrackedBytes = 66,
      .peakTrackedBytes = 77,
      .wgpuLifetimeTextureCreates = 88,
      .wgpuLifetimeBufferCreates = 99,
  };

  const FrameMemorySample memory = internal::MemorySampleFromPresentationResources(resources);
  EXPECT_EQ(memory.activeTileBytes, 22u);
  EXPECT_EQ(memory.overviewTileBytes, 33u);
  EXPECT_EQ(memory.retiredBytes, 99u);
  EXPECT_EQ(memory.totalTrackedBytes, 66u);
  EXPECT_EQ(memory.peakTrackedBytes, 77u);
  EXPECT_EQ(memory.wgpuLifetimeTextureCreates, 88u);
  EXPECT_EQ(memory.wgpuLifetimeBufferCreates, 99u);

  const FrameMissResourceTelemetry telemetry =
      internal::FrameMissTelemetryFromPresentationResources(resources);
  EXPECT_EQ(telemetry.activeTileBytes, memory.activeTileBytes);
  EXPECT_EQ(telemetry.overviewTileBytes, memory.overviewTileBytes);
  EXPECT_EQ(telemetry.retiredBytes, memory.retiredBytes);
  EXPECT_EQ(telemetry.totalTrackedBytes, memory.totalTrackedBytes);
  EXPECT_EQ(telemetry.peakTrackedBytes, memory.peakTrackedBytes);
  EXPECT_EQ(telemetry.wgpuLifetimeTextureCreates, memory.wgpuLifetimeTextureCreates);
  EXPECT_EQ(telemetry.wgpuLifetimeBufferCreates, memory.wgpuLifetimeBufferCreates);
}

TEST(EditorShellPresentationTest, PresentationUsesFramebufferScaleInsteadOfRasterDpr) {
  ViewportState viewport;
  viewport.devicePixelRatio = 1.0;
  viewport.zoom = 1.0;
  viewport.panScreenPoint = Vector2d(320.0, 240.0);
  viewport.panDocPoint = Vector2d(100.0, 60.0);

  const Transform2d framebufferFromDocument =
      PresentedFramebufferFromDocumentTransform(viewport, Vector2d(2.0, 2.0));
  EXPECT_EQ(framebufferFromDocument.transformPosition(Vector2d(0.0, 0.0)), Vector2d(440.0, 360.0));
  EXPECT_EQ(framebufferFromDocument.transformPosition(Vector2d(200.0, 120.0)),
            Vector2d(840.0, 600.0));
}

TEST(EditorShellInternalTest, CursorForTransformHandleIntentMapsResizeAndRotateHandles) {
  EXPECT_EQ(internal::CursorForTransformHandleIntent(
                SelectionTransformHandleIntent{.kind = SelectionTransformHandleKind::None}),
            ImGuiMouseCursor_Arrow);
  EXPECT_EQ(internal::CursorForTransformHandleIntent(
                SelectionTransformHandleIntent{.kind = SelectionTransformHandleKind::Rotate}),
            ImGuiMouseCursor_ResizeAll);
  EXPECT_EQ(internal::CursorForTransformHandleIntent(SelectionTransformHandleIntent{
                .kind = SelectionTransformHandleKind::Resize,
                .corner = SelectionTransformCorner::TopLeft,
            }),
            ImGuiMouseCursor_ResizeNWSE);
  EXPECT_EQ(internal::CursorForTransformHandleIntent(SelectionTransformHandleIntent{
                .kind = SelectionTransformHandleKind::Resize,
                .corner = SelectionTransformCorner::BottomRight,
            }),
            ImGuiMouseCursor_ResizeNWSE);
  EXPECT_EQ(internal::CursorForTransformHandleIntent(SelectionTransformHandleIntent{
                .kind = SelectionTransformHandleKind::Resize,
                .corner = SelectionTransformCorner::TopRight,
            }),
            ImGuiMouseCursor_ResizeNESW);
  EXPECT_EQ(internal::CursorForTransformHandleIntent(SelectionTransformHandleIntent{
                .kind = SelectionTransformHandleKind::Resize,
                .corner = SelectionTransformCorner::BottomLeft,
            }),
            ImGuiMouseCursor_ResizeNESW);
}

// INVARIANT: DragAnchor has a dedicated cursor in the shell; use the plain nib here only as
// an inert fallback for the test helper.
TEST(EditorShellInternalTest, PenCursorHintForIntentMapsEachHoverIntentToItsNib) {
  EXPECT_EQ(internal::PenCursorHintForIntent(PenHoverIntent::PlaceAnchor), PenCursorHint::Base);
  EXPECT_EQ(internal::PenCursorHintForIntent(PenHoverIntent::ClosePath), PenCursorHint::Close);
  EXPECT_EQ(internal::PenCursorHintForIntent(PenHoverIntent::InsertAnchor), PenCursorHint::Add);
  EXPECT_EQ(internal::PenCursorHintForIntent(PenHoverIntent::DragAnchor), PenCursorHint::Base);
}

TEST(EditorShellInternalTest, TextToolHintShowsOnlyWhileIdle) {
  const std::string_view idleHint =
      internal::TextToolHintLabel(/*isEditing=*/false, /*isDraggingBox=*/false);
  EXPECT_NE(idleHint.find("Double-click"), std::string_view::npos) << idleHint;
  EXPECT_NE(idleHint.find("Drag"), std::string_view::npos) << idleHint;

  EXPECT_TRUE(internal::TextToolHintLabel(/*isEditing=*/true, /*isDraggingBox=*/false).empty());
  EXPECT_TRUE(internal::TextToolHintLabel(/*isEditing=*/false, /*isDraggingBox=*/true).empty());
  EXPECT_TRUE(internal::TextToolHintLabel(/*isEditing=*/true, /*isDraggingBox=*/true).empty());
}

TEST(EditorShellInternalTest, ActiveAttributePaintSlotHandlesNoneColorAndCustomValues) {
  const internal::ToolbarPaintSlotState none =
      internal::ToolbarPaintSlotStateForActiveAttribute("none");
  EXPECT_TRUE(none.isNone);
  EXPECT_FALSE(none.isCustom);

  const internal::ToolbarPaintSlotState color =
      internal::ToolbarPaintSlotStateForActiveAttribute("#123456");
  EXPECT_FALSE(color.isNone);
  EXPECT_FALSE(color.isCustom);
  EXPECT_EQ(color.color, css::RGBA::RGB(0x12, 0x34, 0x56));

  const internal::ToolbarPaintSlotState custom =
      internal::ToolbarPaintSlotStateForActiveAttribute("url(#paint)");
  EXPECT_FALSE(custom.isNone);
  EXPECT_TRUE(custom.isCustom);
  EXPECT_EQ(custom.color, internal::PaintServerFallbackColor());
  EXPECT_EQ(custom.customLabel, "url(#paint)");
}

TEST(EditorShellInternalTest, PaintServerSlotHandlesVariantPaintSources) {
  const css::RGBA currentColor = css::RGBA::RGB(0x10, 0x20, 0x30);

  const internal::ToolbarPaintSlotState none = internal::ToolbarPaintSlotStateForPaintServer(
      svg::PaintServer(svg::PaintServer::None{}), currentColor, nullptr, std::nullopt);
  EXPECT_TRUE(none.isNone);

  const internal::ToolbarPaintSlotState solid = internal::ToolbarPaintSlotStateForPaintServer(
      svg::PaintServer(svg::PaintServer::Solid(css::Color(css::Color::CurrentColor{}))),
      currentColor, nullptr, std::nullopt);
  EXPECT_FALSE(solid.isNone);
  EXPECT_FALSE(solid.isCustom);
  EXPECT_EQ(solid.color, currentColor);

  const internal::ToolbarPaintSlotState referenced = internal::ToolbarPaintSlotStateForPaintServer(
      svg::PaintServer(svg::PaintServer::ElementReference(
          svg::Reference("other.svg#paint"), css::Color(css::RGBA::RGB(0x80, 0x40, 0x20)))),
      currentColor, nullptr, std::nullopt);
  EXPECT_FALSE(referenced.isNone);
  EXPECT_TRUE(referenced.isCustom);
  ASSERT_TRUE(referenced.reference.has_value());
  EXPECT_EQ(referenced.reference->href, "other.svg#paint");
  EXPECT_TRUE(referenced.reference->external);
  EXPECT_EQ(referenced.color, css::RGBA::RGB(0x80, 0x40, 0x20));

  const internal::ToolbarPaintSlotState contextFill = internal::ToolbarPaintSlotStateForPaintServer(
      svg::PaintServer(svg::PaintServer::ContextFill{}), currentColor, nullptr, std::nullopt);
  EXPECT_FALSE(contextFill.isNone);
  EXPECT_TRUE(contextFill.isCustom);
  EXPECT_EQ(contextFill.customLabel, "context-fill");

  const internal::ToolbarPaintSlotState contextStroke =
      internal::ToolbarPaintSlotStateForPaintServer(
          svg::PaintServer(svg::PaintServer::ContextStroke{}), currentColor, nullptr, std::nullopt);
  EXPECT_FALSE(contextStroke.isNone);
  EXPECT_TRUE(contextStroke.isCustom);
  EXPECT_EQ(contextStroke.customLabel, "context-stroke");
}

TEST(EditorShellInternalTest, PaintChipLabelUsesReferenceCustomAndFallbackText) {
  internal::ToolbarPaintSlotState referenced;
  referenced.reference = internal::ToolbarPaintReferenceState{.href = "#very_long_gradient_name"};
  EXPECT_EQ(internal::PaintChipLabel("Fill", referenced), "Fill #very_lon...");

  internal::ToolbarPaintSlotState custom;
  custom.customLabel = "context-fill";
  EXPECT_EQ(internal::PaintChipLabel("Stroke", custom), "Stroke context-fill");

  internal::ToolbarPaintSlotState fallback;
  EXPECT_EQ(internal::PaintChipLabel("Fill", fallback), "Fill custom");
}

TEST(EditorShellInternalTest, SelectionChipLabelsClampAndNormalizeValues) {
  EXPECT_EQ(internal::SelectionSizeChipLabel(Box2d::FromXYWH(10.0, 20.0, -13.6, 7.4)), "14 x 7");
  EXPECT_EQ(internal::SelectionPositionChipLabel(Box2d::FromXYWH(-2.4, 3.6, 10.0, 20.0)),
            "(-2, 4)");
  EXPECT_EQ(internal::SelectionAngleChipLabel(Transform2d::Rotate(0.0)), "0 deg");
  EXPECT_EQ(internal::SelectionAngleChipLabel(Transform2d::Rotate(3.5)), "-159 deg");
}

TEST(EditorShellInternalTest, GeometryHelpersClampPaneWidthAndTransformBounds) {
  EXPECT_TRUE(
      internal::ContainsScreenPoint(Box2d::FromXYWH(10.0, 20.0, 30.0, 40.0), ImVec2(40.0f, 60.0f)));
  EXPECT_FALSE(
      internal::ContainsScreenPoint(Box2d::FromXYWH(10.0, 20.0, 30.0, 40.0), ImVec2(40.1f, 60.0f)));

  EXPECT_FLOAT_EQ(internal::ClampSourcePaneWidthForWindow(500.0f, 1100.0f), 500.0f);
  EXPECT_FLOAT_EQ(internal::ClampSourcePaneWidthForWindow(50.0f, 1100.0f), 240.0f);
  EXPECT_FLOAT_EQ(internal::ClampSourcePaneWidthForWindow(1200.0f, 1100.0f), 660.0f);

  const Box2d transformed = internal::TransformDocumentBox(
      Box2d::FromXYWH(0.0, 0.0, 10.0, 20.0), Transform2d::Translate(Vector2d(5.0, -3.0)));
  EXPECT_EQ(transformed.topLeft, Vector2d(5.0, -3.0));
  EXPECT_EQ(transformed.bottomRight, Vector2d(15.0, 17.0));
}

TEST(EditorShellInternalTest, TextFormatBarCapturesCanvasInputWithinItsLayoutRect) {
  const Box2d toolPaletteRect = Box2d::FromXYWH(210.0, 40.0, 180.0, 44.0);
  const std::optional<Box2d> formatBarRect = internal::TextFormatBarScreenRect(
      ImVec2(10.0f, 20.0f), ImVec2(580.0f, 360.0f), toolPaletteRect,
      /*visible=*/true, /*barHeight=*/48.0f);
  ASSERT_TRUE(formatBarRect.has_value());
  EXPECT_DOUBLE_EQ(formatBarRect->topLeft.y, 92.0);
  EXPECT_DOUBLE_EQ(formatBarRect->width(), TextFormatBarPresenter::PreferredWidth());

  const Box2d referenceChipRect = Box2d::FromXYWH(20.0, 300.0, 80.0, 24.0);
  const Box2d editingScopeBreadcrumbRect = Box2d::FromXYWH(20.0, 40.0, 96.0, 32.0);
  const Box2d zoomControlRect = Box2d::FromXYWH(520.0, 320.0, 48.0, 28.0);
  const ImVec2 formatControlPoint(static_cast<float>(formatBarRect->topLeft.x + 20.0),
                                  static_cast<float>(formatBarRect->topLeft.y + 20.0));
  EXPECT_TRUE(internal::CanvasChromeCapturesInput(formatControlPoint, referenceChipRect,
                                                  toolPaletteRect, formatBarRect,
                                                  editingScopeBreadcrumbRect, zoomControlRect));
  EXPECT_TRUE(internal::CanvasChromeCapturesInput(ImVec2(40.0f, 50.0f), referenceChipRect,
                                                  toolPaletteRect, formatBarRect,
                                                  editingScopeBreadcrumbRect, zoomControlRect));
  EXPECT_FALSE(internal::CanvasChromeCapturesInput(ImVec2(150.0f, 220.0f), referenceChipRect,
                                                   toolPaletteRect, formatBarRect,
                                                   editingScopeBreadcrumbRect, zoomControlRect));

  EXPECT_FALSE(internal::TextFormatBarScreenRect(ImVec2(10.0f, 20.0f), ImVec2(580.0f, 360.0f),
                                                 toolPaletteRect,
                                                 /*visible=*/false, /*barHeight=*/48.0f)
                   .has_value());
}

TEST(EditorShellInternalTest, DisabledSourceFocusClearsBeforePendingEditsReachThePane) {
  for (const bool flushBeforeDisable : {false, true}) {
    SCOPED_TRACE(flushBeforeDisable ? "writeback awaiting source pane" : "queued insertion");
    EditorApp app;
    ASSERT_THAT(app.loadFromString(kInitialSvg), testing::Eq(true));
    auto target = app.document().document().querySelector("#target");
    ASSERT_THAT(target, testing::Optional(testing::_));
    app.setSelection(*target);
    TextEditor source;
    source.setText(kInitialSvg);
    source.resetTextChanged();
    source.setFocusPartition(ComputeFocusPartition(app.document().document(), *target));
    ASSERT_THAT(source.hasFocusPartition(), testing::Eq(true));

    svg::SVGDocument& document = app.document().document();
    svg::SVGRectElement inserted = svg::SVGRectElement::Create(document);
    inserted.setAttribute("id", "inserted");
    app.applyMutation(EditorCommand::InsertElementCommand(document.svgElement(), inserted));
    if (flushBeforeDisable) {
      ASSERT_THAT(app.flushFrame(), testing::Eq(true));
      ASSERT_THAT(app.document().hasUnmirroredSourceDeltas(), testing::Eq(true));
    } else {
      ASSERT_THAT(app.document().hasPendingMutations(), testing::Eq(true));
    }
    const std::string beforeText = source.getText();
    const auto beforeVersion = app.document().currentFrameVersion();
    const bool beforePending = app.document().hasPendingMutations();
    const bool beforeUnmirrored = app.document().hasUnmirroredSourceDeltas();

    EXPECT_THAT(internal::DeferSourceFocusWhileAwaitingEdits(source, /*focusEnabled=*/false),
                testing::Eq(false));
    EXPECT_THAT(source.hasFocusPartition(), testing::Eq(false));
    EXPECT_THAT(source.getText(), testing::Eq(beforeText));
    EXPECT_THAT(source.isTextChanged(), testing::Eq(false));
    EXPECT_THAT(app.document().currentFrameVersion(), testing::Eq(beforeVersion));
    EXPECT_THAT(app.document().hasPendingMutations(), testing::Eq(beforePending));
    EXPECT_THAT(app.document().hasUnmirroredSourceDeltas(), testing::Eq(beforeUnmirrored));
  }
}

TEST(EditorShellInternalTest, EnabledSourceFocusRetainsPartitionWhileAwaitingEdits) {
  TextEditor source;
  source.setText("root\nhidden\ntarget");
  source.resetTextChanged();
  source.setFocusPartition(FocusPartition{
      .fullColor = {{.startLine = 2, .endLine = 3}},
      .hidden = {{.startLine = 1, .endLine = 2}},
  });
  ASSERT_THAT(source.hasFocusPartition(), testing::Eq(true));

  EXPECT_THAT(internal::DeferSourceFocusWhileAwaitingEdits(source, /*focusEnabled=*/true),
              testing::Eq(true));
  EXPECT_THAT(source.hasFocusPartition(), testing::Eq(true));
  EXPECT_THAT(source.isPositionInsideFocusRange(Coordinates(2, 0)), testing::Eq(true));
  EXPECT_THAT(source.isPositionInsideFocusRange(Coordinates(1, 0)), testing::Eq(false));
  EXPECT_THAT(source.getText(), testing::Eq("root\nhidden\ntarget"));
  EXPECT_THAT(source.isTextChanged(), testing::Eq(false));
}

TEST(EditorShellInternalTest, StructuralDocumentActionsWaitForExclusiveDomOwnership) {
  EXPECT_FALSE(internal::GroupOperationCanDispatch(
      /*rendererBusy=*/true, GroupOperationAvailability{.canApply = true}));
  EXPECT_FALSE(internal::GroupOperationCanDispatch(
      /*rendererBusy=*/false, GroupOperationAvailability{.reason = "Select more elements"}));
  EXPECT_TRUE(internal::GroupOperationCanDispatch(
      /*rendererBusy=*/false, GroupOperationAvailability{.canApply = true}));

  EXPECT_FALSE(internal::PendingDocumentReplacementCanProcess(
      /*hasPendingRequest=*/false, /*documentWriteAvailable=*/true,
      /*hasPendingMutations=*/false));
  EXPECT_FALSE(internal::PendingDocumentReplacementCanProcess(
      /*hasPendingRequest=*/true, /*documentWriteAvailable=*/false,
      /*hasPendingMutations=*/false));
  EXPECT_FALSE(internal::PendingDocumentReplacementCanProcess(
      /*hasPendingRequest=*/true, /*documentWriteAvailable=*/true,
      /*hasPendingMutations=*/true));
  EXPECT_TRUE(internal::PendingDocumentReplacementCanProcess(
      /*hasPendingRequest=*/true, /*documentWriteAvailable=*/true,
      /*hasPendingMutations=*/false));
}

TEST(EditorShellInternalTest, CompactChromeCapturesSheetAndUsesTouchHint) {
  const Box2d panelRect = Box2d::FromXYWH(480.0, 52.0, 360.0, 338.0);
  EXPECT_TRUE(internal::CanvasChromeCapturesInput(
      ImVec2(500.0f, 100.0f), std::nullopt, Box2d::FromXYWH(20.0, 70.0, 156.0, 60.0), std::nullopt,
      std::nullopt, Box2d::FromXYWH(20.0, 320.0, 44.0, 44.0), panelRect));
  EXPECT_NE(internal::TextToolHintLabel(/*isEditing=*/false, /*isDraggingBox=*/false,
                                        /*touchPreferred=*/true)
                .find("Double-tap"),
            std::string_view::npos);
}

TEST(EditorShellInternalTest, HiddenCanvasScrollbarsDoNotCaptureCanvasInput) {
  ViewportState viewport;
  viewport.paneOrigin = Vector2d(0.0, 0.0);
  viewport.paneSize = Vector2d(100.0, 100.0);
  viewport.documentViewBox = Box2d::FromXYWH(0.0, 0.0, 400.0, 400.0);
  viewport.zoom = 1.0;
  viewport.panDocPoint = Vector2d(50.0, 50.0);
  viewport.panScreenPoint = Vector2d(50.0, 50.0);

  const Vector2d bottomRailPoint(50.0, 95.0);
  EXPECT_TRUE(internal::CanvasScrollbarsCaptureInput(true, viewport, bottomRailPoint));
  EXPECT_FALSE(internal::CanvasScrollbarsCaptureInput(false, viewport, bottomRailPoint));
}

TEST(EditorShellInternalTest, XrayPointerMovementUsesTwoScreenPixelThreshold) {
  const Vector2d start(100.0, 80.0);
  constexpr double kPixelsPerDocUnit = 0.68;
  EXPECT_FALSE(internal::XrayPointerMoved(start, start + Vector2d(1.0 / kPixelsPerDocUnit, 0.0),
                                          kPixelsPerDocUnit));
  EXPECT_FALSE(internal::XrayPointerMoved(start, start + Vector2d(0.5, 0.0), kPixelsPerDocUnit));
  EXPECT_TRUE(internal::XrayPointerMoved(start, start + Vector2d(4.0, 0.0), kPixelsPerDocUnit));
}

TEST(EditorShellInternalTest, ActivePaintStateUsesFillAndStrokeAttributes) {
  ActivePaintStyle style;
  style.fill = "#ff0000";
  style.stroke = "url(#paint)";

  const internal::ToolbarPaintState state = internal::ToolbarPaintStateForActivePaint(style);

  EXPECT_FALSE(state.fill.isNone);
  EXPECT_FALSE(state.fill.isCustom);
  EXPECT_EQ(state.fill.color, css::RGBA::RGB(0xff, 0x00, 0x00));
  EXPECT_FALSE(state.stroke.isNone);
  EXPECT_TRUE(state.stroke.isCustom);
  EXPECT_EQ(state.stroke.customLabel, "url(#paint)");
}

TEST(EditorShellInternalTest, ActivePaintStyleDefaultsToWhiteFillBlackStroke) {
  const ActivePaintStyle style;
  EXPECT_EQ(style.fill, "white");
  EXPECT_EQ(style.stroke, "black");
}

TEST(EditorShellInternalTest, SwapActivePaintSwapsFillAndStroke) {
  ActivePaintStyle style;
  style.fill = "#112233";
  style.stroke = "#445566";
  internal::SwapActivePaint(style);
  EXPECT_EQ(style.fill, "#445566");
  EXPECT_EQ(style.stroke, "#112233");

  ActivePaintStyle fresh;
  internal::SwapActivePaint(fresh);
  EXPECT_EQ(fresh.fill, "black");
  EXPECT_EQ(fresh.stroke, "white");
}

TEST(EditorShellInternalTest, SvgPaintStringForSlotCoversNoneSolidAndReference) {
  internal::ToolbarPaintSlotState none;
  none.isNone = true;
  EXPECT_EQ(internal::SvgPaintStringForSlot(none), "none");

  internal::ToolbarPaintSlotState solid;
  solid.isNone = false;
  solid.color = css::RGBA::RGB(0x11, 0x22, 0x33);
  EXPECT_EQ(internal::SvgPaintStringForSlot(solid), css::RGBA::RGB(0x11, 0x22, 0x33).toHexString());

  internal::ToolbarPaintSlotState reference;
  reference.isNone = false;
  reference.isCustom = true;
  internal::ToolbarPaintReferenceState ref;
  ref.href = "#grad";
  reference.reference = ref;
  EXPECT_EQ(internal::SvgPaintStringForSlot(reference), "url(#grad)");

  reference.reference->href = "#a (%2520b";
  EXPECT_THAT(internal::SvgPaintStringForSlot(reference), testing::Eq(R"(url(#a\20 \28 %2520b))"));

  internal::ToolbarPaintSlotState context;
  context.isNone = false;
  context.isCustom = true;
  context.customLabel = "context-fill";
  EXPECT_EQ(internal::SvgPaintStringForSlot(context), "context-fill");
}

TEST(EditorShellInternalTest, ReferencedPaintSerializerRetainsUnresolvedFallbackColors) {
  const css::RGBA currentColor = css::RGBA::RGB(0x33, 0x66, 0x99);
  for (const auto& [color, expected] : std::vector<std::pair<css::Color, std::string>>{
           {css::Color(css::RGBA::RGB(255, 0, 0)), "url(#missing) #ff0000"},
           {css::Color(css::RGBA(0x33, 0x66, 0x99, 0x80)), "url(#missing) #33669980"},
           {css::Color(css::Color::CurrentColor()), "url(#missing) currentColor"}}) {
    SCOPED_TRACE(expected);
    const svg::PaintServer paint(svg::PaintServer::ElementReference("#missing", color));
    const auto state =
        internal::ToolbarPaintSlotStateForPaintServer(paint, currentColor, nullptr, std::nullopt);
    EXPECT_EQ(internal::SvgPaintStringForSlot(state), expected);
  }
}

TEST(EditorShellInternalTest, FillStrokeWidgetLayoutAndHitTestClassifyRegions) {
  const ImVec2 widgetMin(100.0f, 200.0f);
  const ImVec2 widgetMax(widgetMin.x + 120.0f, widgetMin.y + 44.0f);
  const internal::FillStrokeWidgetLayout layout =
      internal::ComputeFillStrokeWidgetLayout(widgetMin, widgetMax);

  const auto center = [](const ImVec2& a, const ImVec2& b) {
    return ImVec2((a.x + b.x) * 0.5f, (a.y + b.y) * 0.5f);
  };
  const auto hit = [&](const ImVec2& p, bool fillCustom, bool strokeCustom, bool fillActive) {
    return internal::HitTestFillStrokeWidget(layout, p, fillCustom, strokeCustom, fillActive);
  };

  EXPECT_EQ(hit(center(layout.swapMin, layout.swapMax), false, false, true),
            internal::FillStrokeWidgetRegion::Swap);
  EXPECT_EQ(hit(center(layout.noneMin, layout.noneMax), false, false, true),
            internal::FillStrokeWidgetRegion::SetNone);

  const ImVec2 overlap(layout.fillMax.x - 3.0f, layout.fillMax.y - 3.0f);
  EXPECT_EQ(hit(overlap, false, false, true), internal::FillStrokeWidgetRegion::FillSwatch);
  EXPECT_EQ(hit(overlap, false, false, false), internal::FillStrokeWidgetRegion::StrokeSwatch);
  const ImVec2 fillOnly(layout.fillMin.x + 4.0f, layout.fillMin.y + 4.0f);
  const ImVec2 strokeOnly(layout.strokeMax.x - 4.0f, layout.strokeMax.y - 4.0f);
  EXPECT_EQ(hit(fillOnly, false, false, false), internal::FillStrokeWidgetRegion::FillSwatch);
  EXPECT_EQ(hit(strokeOnly, false, false, true), internal::FillStrokeWidgetRegion::StrokeSwatch);

  const ImVec2 fillChip = center(layout.fillChipMin, layout.fillChipMax);
  EXPECT_EQ(hit(fillChip, false, false, true), internal::FillStrokeWidgetRegion::None);
  EXPECT_EQ(hit(fillChip, true, false, true), internal::FillStrokeWidgetRegion::FillChip);
  const ImVec2 strokeChip = center(layout.strokeChipMin, layout.strokeChipMax);
  EXPECT_EQ(hit(strokeChip, false, true, true), internal::FillStrokeWidgetRegion::StrokeChip);
}

TEST(EditorShellInternalTest, FillStrokeWidgetInteractionStateIgnoresBusyHandoffsDuringDrag) {
  const internal::FillStrokeWidgetInteractionState idleDrag =
      internal::ResolveFillStrokeWidgetInteractionState(
          /*hasDocument=*/true, /*rendererBusy=*/false, /*canvasInteractionActive=*/true,
          /*paintSnapshotMatchesSelection=*/true);
  const internal::FillStrokeWidgetInteractionState busyDrag =
      internal::ResolveFillStrokeWidgetInteractionState(
          /*hasDocument=*/true, /*rendererBusy=*/true, /*canvasInteractionActive=*/true,
          /*paintSnapshotMatchesSelection=*/true);
  EXPECT_EQ(idleDrag.canEdit, busyDrag.canEdit);
  EXPECT_EQ(idleDrag.refreshPaintSnapshot, busyDrag.refreshPaintSnapshot);
  EXPECT_FALSE(idleDrag.canEdit);
  EXPECT_FALSE(idleDrag.refreshPaintSnapshot);

  const internal::FillStrokeWidgetInteractionState firstDragFrame =
      internal::ResolveFillStrokeWidgetInteractionState(
          /*hasDocument=*/true, /*rendererBusy=*/false, /*canvasInteractionActive=*/true,
          /*paintSnapshotMatchesSelection=*/false);
  EXPECT_FALSE(firstDragFrame.canEdit);
  EXPECT_TRUE(firstDragFrame.refreshPaintSnapshot);

  const internal::FillStrokeWidgetInteractionState settled =
      internal::ResolveFillStrokeWidgetInteractionState(
          /*hasDocument=*/true, /*rendererBusy=*/false, /*canvasInteractionActive=*/false,
          /*paintSnapshotMatchesSelection=*/true);
  EXPECT_TRUE(settled.canEdit);
  EXPECT_TRUE(settled.refreshPaintSnapshot);
}

TEST(EditorShellInternalTest, SourceHelpersPreferInitialSourceAndCanonicalizeTrailingNewline) {
  const std::filesystem::path path = TempPathForTest("initial.svg");
  WriteTextFile(path, "<svg id=\"from-file\"/>\n");

  EditorShellOptions sourceOptions;
  sourceOptions.svgPath = path.string();
  sourceOptions.initialSource = "<svg id=\"from-memory\"/>";
  EXPECT_EQ(internal::InitialDocumentSyncSource(sourceOptions), "<svg id=\"from-memory\"/>");

  EditorShellOptions fileOptions;
  fileOptions.svgPath = path.string();
  EXPECT_EQ(internal::InitialDocumentSyncSource(fileOptions), "<svg id=\"from-file\"/>\n");

  EditorShellOptions missingOptions;
  missingOptions.svgPath = path.string() + ".missing";
  EXPECT_TRUE(internal::InitialDocumentSyncSource(missingOptions).empty());

  EXPECT_EQ(internal::CanonicalizeForTextEditor("abc\n"), "abc");
  EXPECT_EQ(internal::CanonicalizeForTextEditor("abc"), "abc");
  EXPECT_TRUE(internal::CanonicalizeForTextEditor("").empty());
}

TEST(EditorShellInternalTest, ReferenceHighlightChipLabelCombinesDirections) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kReferencedSvg));
  auto target = app.document().document().querySelector("#target");
  auto paint = app.document().document().querySelector("#paint");
  auto referrer = app.document().document().querySelector("#referrer");
  ASSERT_TRUE(target.has_value());
  ASSERT_TRUE(paint.has_value());
  ASSERT_TRUE(referrer.has_value());

  ReferenceHighlightSummary summary;
  EXPECT_TRUE(internal::ReferenceHighlightChipLabel(summary).empty());

  summary.referencedElements = {*target, *paint};
  EXPECT_EQ(internal::ReferenceHighlightChipLabel(summary), "-> 2");

  summary.referencingElements = {*target, *paint, *referrer};
  EXPECT_EQ(internal::ReferenceHighlightChipLabel(summary), "-> 2  <- 3");

  summary.referencedElements.clear();
  EXPECT_EQ(internal::ReferenceHighlightChipLabel(summary), "<- 3");
}

TEST(EditorShellInternalTest, ElementCollectionHelpersKeepUniqueElementsAndLabels) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kReferencedSvg));

  auto target = app.document().document().querySelector("#target");
  auto paint = app.document().document().querySelector("#paint");
  ASSERT_TRUE(target.has_value());
  ASSERT_TRUE(paint.has_value());

  std::vector<svg::SVGElement> elements;
  internal::AddUniqueElements(&elements, std::vector<svg::SVGElement>{*target, *paint, *target});

  ASSERT_EQ(elements.size(), 2u);
  EXPECT_TRUE(internal::ContainsElement(elements, *target));
  EXPECT_TRUE(internal::ContainsElement(elements, *paint));
  EXPECT_EQ(internal::ElementContextMenuLabel(*target), "<rect> #target");
  EXPECT_EQ(internal::ElementContextMenuLabel(*paint), "<linearGradient> #paint");
}

TEST(EditorShellInternalTest, ResolveDocumentViewBoxUsesViewBoxIntrinsicSizeAndDefault) {
  EditorApp viewBoxApp;
  ASSERT_TRUE(viewBoxApp.loadFromString(kInitialSvg));
  EXPECT_EQ(internal::ResolveDocumentViewBox(viewBoxApp.document().document()),
            Box2d::FromXYWH(0.0, 0.0, 120.0, 80.0));

  EditorApp intrinsicApp;
  ASSERT_TRUE(intrinsicApp.loadFromString(kIntrinsicSizeSvg));
  EXPECT_EQ(internal::ResolveDocumentViewBox(intrinsicApp.document().document()),
            Box2d::FromXYWH(0.0, 0.0, 160.0, 90.0));

  EditorApp defaultApp;
  ASSERT_TRUE(defaultApp.loadFromString("<svg xmlns=\"http://www.w3.org/2000/svg\"/>"));
  EXPECT_EQ(internal::ResolveDocumentViewBox(defaultApp.document().document()),
            Box2d::FromXYWH(0.0, 0.0, 512.0, 512.0));
}

/// A root viewBox with a zero size draws nothing, but the stage keeps an artboard to edit on.
TEST(EditorShellInternalTest, ResolveDocumentViewBoxIgnoresZeroSizeViewBox) {
  EditorApp sizedApp;
  ASSERT_TRUE(sizedApp.loadFromString(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="40" height="30" viewBox="5 5 0 10"/>)svg"));
  EXPECT_THAT(internal::ResolveDocumentViewBox(sizedApp.document().document()),
              testing::Eq(Box2d::FromXYWH(0.0, 0.0, 40.0, 30.0)));

  EditorApp defaultApp;
  ASSERT_TRUE(defaultApp.loadFromString(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" viewBox="5 5 10 0"/>)svg"));
  EXPECT_THAT(internal::ResolveDocumentViewBox(defaultApp.document().document()),
              testing::Eq(Box2d::FromXYWH(0.0, 0.0, 512.0, 512.0)));
}

/// The stage shows the part of the document that the frame shows, so it follows an animated viewBox
/// and returns to the authored one after the animation.
TEST(EditorShellInternalTest, ResolveDocumentViewBoxFollowsTheAnimatedViewBox) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="40" height="40" viewBox="0 0 10 10">
        <set attributeName="viewBox" to="20 20 80 80" dur="2s"/>
        <rect width="100" height="100"/></svg>)svg"));
  svg::SVGDocument& document = app.document().document();
  svg::Renderer renderer;

  document.setTime(1.0);
  renderer.draw(document);
  EXPECT_EQ(internal::ResolveDocumentViewBox(document), Box2d::FromXYWH(20.0, 20.0, 80.0, 80.0));

  document.setTime(3.0);
  renderer.draw(document);
  EXPECT_EQ(internal::ResolveDocumentViewBox(document), Box2d::FromXYWH(0.0, 0.0, 10.0, 10.0));
}

/// Without a viewBox the stage has the root size of the frame, during and after an animation, and
/// whether an attribute or a stylesheet sets that size. The raster canvas never changes it.
TEST(EditorShellInternalTest, ResolveDocumentViewBoxFollowsTheAnimatedRootSize) {
  struct Case {
    std::string_view label;
    std::string_view source;
  };
  for (const Case& testCase :
       {Case{"attribute",
             R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="40" height="40">
               <set attributeName="width" to="80" dur="2s"/><rect width="9" height="9"/></svg>)svg"},
        Case{"stylesheet",
             R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="10" height="10">
               <style>svg { width: 40px; height: 40px }</style>
               <set attributeName="width" to="80" dur="2s"/><rect width="9" height="9"/></svg>)svg"},
        Case{"style attribute",
             R"svg(<svg xmlns="http://www.w3.org/2000/svg" style="width: 40px; height: 40px">
               <set attributeName="width" to="80" dur="2s"/>
               <rect width="9" height="9"/></svg>)svg"}}) {
    SCOPED_TRACE(testCase.label);
    EditorApp app;
    ASSERT_TRUE(app.loadFromString(testCase.source));
    svg::SVGDocument& document = app.document().document();
    svg::Renderer renderer;
    const auto verifyStageMatchesFrameAt = [&](double time, const Vector2i& size) {
      SCOPED_TRACE(time);
      document.setTime(time);
      renderer.draw(document);
      EXPECT_THAT(renderer.takeSnapshot().dimensions, testing::Eq(size));
      const auto isFrameSize = BoxEq(
          Vector2Eq(0.0, 0.0), Vector2Eq(static_cast<double>(size.x), static_cast<double>(size.y)));
      EXPECT_THAT(internal::ResolveDocumentViewBox(document), isFrameSize);

      for (const int zoom : {2, 7}) {
        document.setCanvasSize(size.x * zoom, size.y * zoom);
        EXPECT_THAT(internal::ResolveDocumentViewBox(document), isFrameSize);
        renderer.draw(document);
        EXPECT_THAT(internal::ResolveDocumentViewBox(document), isFrameSize);
      }
      document.useAutomaticCanvasSize();
    };
    verifyStageMatchesFrameAt(1.0, Vector2i(80, 40));
    verifyStageMatchesFrameAt(3.0, Vector2i(40, 40));
  }
}

/// The stage is sized when a document opens, before anything renders it.
TEST(EditorShellInternalTest, ResolveDocumentViewBoxUsesAStylesheetSizeBeforeTheFirstRender) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="10" height="10">
        <style>svg { width: 80px; height: 40px }</style></svg>)svg"));
  EXPECT_THAT(internal::ResolveDocumentViewBox(app.document().document()),
              BoxEq(Vector2Eq(0.0, 0.0), Vector2Eq(80.0, 40.0)));
}

TEST(EditorShellInternalTest, ResolveDocumentViewBoxIgnoresCommittedRasterCanvasSize) {
  // INVARIANT: Hold the authored dimensions fixed while changing the raster canvas. Reading
  // back the committed raster dimensions would feed zoom and DPR into the next viewport size.
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kIntrinsicSizeSvg));
  // INVARIANT: Emulate a raster commit at twice the authored dimensions.
  app.document().document().setCanvasSize(320, 180);
  EXPECT_EQ(internal::ResolveDocumentViewBox(app.document().document()),
            Box2d::FromXYWH(0.0, 0.0, 160.0, 90.0));

  app.document().document().setCanvasSize(8192, 4608);
  EXPECT_EQ(internal::ResolveDocumentViewBox(app.document().document()),
            Box2d::FromXYWH(0.0, 0.0, 160.0, 90.0));
}

TEST(EditorShellInternalTest, BusyFrameReusesCachedViewBoxWithoutWaitingForDocumentAccess) {
  svg::SVGDocument document;
  document.setThreadingMode(svg::ThreadingMode::ConcurrentDom);

  std::atomic<bool> writerReady = false;
  std::atomic<bool> releaseWriter = false;
  std::thread writer([document, &writerReady, &releaseWriter]() mutable {
    svg::DocumentWriteAccess access = document.writeAccess();
    writerReady.store(true, std::memory_order_release);
    while (!releaseWriter.load(std::memory_order_acquire)) {
      std::this_thread::yield();
    }
  });
  while (!writerReady.load(std::memory_order_acquire)) {
    std::this_thread::yield();
  }

  std::future<std::optional<Box2d>> frameViewBox = std::async(std::launch::async, [&] {
    return internal::ResolveDocumentViewBoxForFrame(document, /*rendererBusy=*/true);
  });
  const std::future_status status = frameViewBox.wait_for(std::chrono::milliseconds(100));
  releaseWriter.store(true, std::memory_order_release);
  writer.join();

  ASSERT_EQ(status, std::future_status::ready)
      << "A UI frame must never block on the worker's document write guard.";
  EXPECT_FALSE(frameViewBox.get().has_value())
      << "nullopt tells updatePaneLayout to retain its immutable cached viewBox epoch.";
}

TEST(EditorShellInternalTest, PaintReferenceStateIncludesSameDocumentSourceRange) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kPaintToolbarSvg));
  svg::SVGDocument& document = app.document().document();

  const internal::ToolbarPaintReferenceState local = internal::ToolbarPaintReferenceStateFor(
      &document, document.source(), svg::Reference("#paint"));
  EXPECT_EQ(local.href, "#paint");
  EXPECT_FALSE(local.external);
  ASSERT_TRUE(local.sourceRange.has_value());
  EXPECT_NE(std::string_view(document.source())
                .substr(local.sourceRange->start, local.sourceRange->end - local.sourceRange->start)
                .find("<linearGradient id=\"paint\""),
            std::string_view::npos);

  const internal::ToolbarPaintReferenceState withoutSource =
      internal::ToolbarPaintReferenceStateFor(&document, std::nullopt, svg::Reference("#paint"));
  EXPECT_FALSE(withoutSource.sourceRange.has_value());

  const internal::ToolbarPaintReferenceState external = internal::ToolbarPaintReferenceStateFor(
      &document, document.source(), svg::Reference("other.svg#paint"));
  EXPECT_TRUE(external.external);
  EXPECT_FALSE(external.sourceRange.has_value());
}

class EditorShellTestAccess {
public:
  using NativeSaveOutcome = EditorShell::NativeSaveOutcome;

  static void SetAnimationPreview(EditorShell& shell, bool enabled) {
    shell.setAnimationPreview(enabled);
  }
  static void SeekPausedPreview(EditorShell& shell, double seconds) {
    shell.previewPaused_ = true;
    shell.pendingPreviewSeek_ = seconds;
  }
  static void AdvanceAnimationPreview(EditorShell& shell, double nowSeconds,
                                      EditorFrameKind frameKind = EditorFrameKind::Scheduled) {
    shell.advanceAnimationPreview(nowSeconds, frameKind);
  }
  static bool PreviewInputReady(const EditorShell& shell) {
    return shell.animationFramePresented() && !shell.animationResetPending_ &&
           !shell.renderCoordinator_.renderWorker().isBusy();
  }
  static void SetPreviewStart(EditorShell& shell, double seconds) {
    shell.animationPreviewStartSeconds_ = seconds;
  }
  static void ClearPreviewPointer(EditorShell& shell) { shell.resetPreviewPointer(); }
  static void SetPreviewResetPending(EditorShell& shell, bool pending) {
    shell.animationResetPending_ = pending;
  }
  static std::size_t QueuedPreviewEdges(const EditorShell& shell) {
    return shell.previewPointerEdges_.size();
  }
  static void QueuePreviewClick(EditorShell& shell, const svg::SVGElement& target, Vector2d point,
                                const std::vector<svg::SVGElement>& instancePath) {
    for (bool pressed : {true, false}) {
      shell.previewPointerInput_ = {
          .point = point,
          .target = target,
          .instancePath = instancePath,
          .documentGeneration = shell.app_.document().documentGeneration(),
          .pressed = pressed,
          .released = !pressed,
      };
      shell.queuePreviewPointerEdge();
    }
  }
  static void ApplyPreviewInputAt(EditorShell& shell, double nowSeconds) {
    shell.applyPreviewPointerInput(nowSeconds);
  }
  static bool IsAnimationPreview(const EditorShell& shell) { return shell.animationPreview_; }
  static bool ViewportInitialized(const EditorShell& shell) { return shell.viewportInitialized_; }
  static Box2d ToolPaletteRect(const EditorShell& shell) {
    const ViewportState& viewport = shell.interactionController_.viewport();
    return shell.toolPaletteScreenRect(
        ImVec2(static_cast<float>(viewport.paneOrigin.x),
               static_cast<float>(viewport.paneOrigin.y)),
        ImVec2(static_cast<float>(viewport.paneSize.x), static_cast<float>(viewport.paneSize.y)));
  }
  static bool AnimationResetPending(const EditorShell& shell) {
    return shell.animationResetPending_;
  }
  static void HoldAnimationAtStart(EditorShell& shell) {
    shell.animationPreviewStartSeconds_ = std::numeric_limits<double>::max();
  }
  static std::optional<svg::SVGElement> PreviewHoveredElement(const EditorShell& shell) {
    return shell.previewHoveredElement_;
  }
  static std::vector<std::pair<svg::EventType, RcString>> HoverTransition(
      EditorShell& shell, const std::optional<svg::SVGElement>& target,
      const std::vector<svg::SVGElement>& instancePath = {}) {
    std::vector<EditorShell::PreviewMouseDispatch> events;
    shell.collectPreviewHoverEvents(target, events, instancePath);
    std::vector<std::pair<svg::EventType, RcString>> result;
    for (const auto& event : events) {
      result.emplace_back(event.type, event.target.id());
    }
    return result;
  }
  static Box2d AnimationControlRect(const EditorShell& shell) {
    return shell.animationPreviewControlScreenRect();
  }

  static EditorApp& App(EditorShell& shell) { return shell.app_; }
  static const EditorApp& App(const EditorShell& shell) { return shell.app_; }
#ifdef DONNER_EDITOR_WGPU
  static svg::RendererReadbackStats PeekIconRendererReadbacks(const EditorShell& shell) {
    return shell.directOverlayRenderer_ != nullptr
               ? shell.directOverlayRenderer_->peekReadbackStats()
               : svg::RendererReadbackStats{};
  }
#ifndef __EMSCRIPTEN__
  static void InitializeDeferredNativeCursors(EditorShell& shell) {
    shell.initializeDeferredNativeCursors();
  }
  static bool NativeCursorsValid(const EditorShell& shell) {
    return shell.rotateCursorSet_.valid();
  }
  static bool NativeCursorFirstPresentationObserved(const EditorShell& shell) {
    return shell.nativeCursorFirstPresentationObserved_;
  }
  static bool ApplyNativeSelectCursor(EditorShell& shell) {
    return shell.rotateCursorSet_.setSelectCursor();
  }
  static std::optional<EditorCursorVariant> ActiveNativeCursor(const EditorShell& shell) {
    return shell.rotateCursorSet_.activeCursor();
  }
#endif
#endif
  static std::size_t PendingHistoryActionCount(const EditorShell& shell) {
    return shell.pendingHistoryActions_.size();
  }

  static void RequestUndo(EditorShell& shell) {
    shell.requestHistoryAction(EditorShell::HistoryAction::Undo);
  }

  static void RequestRedo(EditorShell& shell) {
    shell.requestHistoryAction(EditorShell::HistoryAction::Redo);
  }

  static TextEditor& Source(EditorShell& shell) { return shell.textEditor_; }
  static bool SourceTextSyncPending(const EditorShell& shell) {
    return shell.textEditor_.isTextChanged() ||
           shell.documentSyncController_.hasPendingSourceTextSync();
  }
  static const TextEditor& Source(const EditorShell& shell) { return shell.textEditor_; }

  static ImFont* UiBoldFont(const EditorShell& shell) { return shell.uiFontBold_; }
  static ImFont* CodeFont(const EditorShell& shell) { return shell.codeFont_; }

  static bool RotateCursorSetValid(const EditorShell& shell) {
    return shell.rotateCursorSet_.valid();
  }

  static void RequestFontPreviews(EditorShell& shell, std::vector<std::string> families) {
    shell.visibleFontPreviewFamilies_.insert(families.begin(), families.end());
    shell.requestFontPreviews(families);
  }

  static void PrepareSingleFontPreviewRequest(EditorShell& shell, std::string family) {
    shell.pendingFontPreviews_.clear();
    shell.waitingFontPreviews_.clear();
    shell.fontPreviewInFlight_.reset();
    shell.sampleThumbnailInFlightIndex_.reset();
    shell.fontPreviewBitmaps_.erase(family);
    shell.fontPreviewIdentities_.erase(family);
    RequestFontPreviews(shell, {std::move(family)});
  }

  /// Drops the startup queue of background font previews, so no preview work shares the render
  /// worker with a test's foreground renders.
  static void DropBackgroundFontPreviews(EditorShell& shell) {
    shell.pendingFontPreviews_.clear();
    shell.backgroundFontPreviewFamilies_.clear();
  }

  static std::size_t PendingFontPreviewCount(const EditorShell& shell) {
    return shell.pendingFontPreviews_.size();
  }

  static void PumpPickerPreviews(gui::EditorWindow& window, EditorShell& shell) {
    window.pollIdleGpu();
    shell.prepareFrame();
    window.beginFrame();
    shell.runFrame();
    window.endFrame();
  }

  static void AdvanceVisiblePreviews(EditorShell& shell) { shell.advanceVisiblePreviews(); }

  static void AdvanceFontPreviewGeneration(EditorShell& shell) {
    shell.advanceFontPreviewGeneration();
  }

  static std::size_t RequestedAuxiliaryPreviewCount(const EditorShell& shell) {
    return shell.renderCoordinator_.renderWorker().sampleThumbnailRenderStats().requested;
  }

  static SampleThumbnailRenderStats SampleThumbnailStats(const EditorShell& shell) {
    return shell.renderCoordinator_.renderWorker().sampleThumbnailRenderStats();
  }

  static const std::vector<bool>& SampleThumbnailRegistrationsPending(const EditorShell& shell) {
    return shell.sampleThumbnailRegistrationPending_;
  }

  static const std::vector<bool>& SampleThumbnailRegistrationsFailed(const EditorShell& shell) {
    return shell.sampleThumbnailRegistrationFailed_;
  }

  static std::optional<std::uint64_t> SampleThumbnailPresentationAdmission(
      const EditorShell& shell) {
    return shell.sampleThumbnailPresentationAdmission_;
  }

  static void BeginSampleThumbnailResult(EditorShell& shell, std::size_t index) {
    shell.initializeSampleThumbnailSlots(GetEditorSampleCatalog().size());
    shell.showSamplePicker_ = true;
    shell.visibleSamplePreviewIndices_.insert(index);
    shell.sampleThumbnailInFlightIndex_ = index;
  }

  static void HandleSampleThumbnailResult(EditorShell& shell, SampleThumbnailRenderResult result) {
    result.taskGeneration = shell.previewTaskGeneration_;
    shell.handleAuxiliaryPreviewResult(std::move(result));
  }

  static bool SampleThumbnailLaneDrained(const EditorShell& shell) {
    return shell.sampleThumbnailLaneDrained(SampleThumbnailRenderStats{});
  }

  static std::size_t LayerThumbnailRefreshCount(const EditorShell& shell) {
    return shell.layersPanel_.thumbnailRefreshCount();
  }

  static std::size_t LayerThumbnailRenderAttempts(const EditorShell& shell) {
    return shell.layersPanel_.thumbnailRenderAttemptCount();
  }

  static std::size_t LayerThumbnailCacheInspections(const EditorShell& shell) {
    return shell.layersPanel_.thumbnailCacheInspectionCountForTesting();
  }

  static std::size_t RenderedLayerThumbnailCount(const EditorShell& shell) {
    return shell.layerInspectorStatusForReadback().thumbnailRefreshStats.renderedCount;
  }

  static bool ForegroundPresentationAcknowledged(const EditorShell& shell) {
    return shell.foregroundPresentationAcknowledged();
  }

  static std::optional<gui::EditorWindow::PresentedDocumentFrameIdentity>
  ForegroundPresentationObligation(const EditorShell& shell) {
    return shell.foregroundPresentationObligation_;
  }

  static void SetForegroundPresentationObligation(
      EditorShell& shell, gui::EditorWindow::PresentedDocumentFrameIdentity identity) {
    shell.foregroundPresentationObligation_ = identity;
  }

  static bool MotionTimelineOpen(const EditorShell& shell) { return shell.motionTimelineOpen_; }
  static bool PosingMotionTarget(const EditorShell& shell) { return shell.posingMotionTarget(); }
  static bool MotionPaused(const EditorShell& shell) { return shell.motionPaused_; }
  static bool MotionLoop(const EditorShell& shell) { return shell.motionLoop_; }
  static bool MotionRecording(const EditorShell& shell) { return shell.motionRecording_; }
  static float MotionDockTop(const EditorShell& shell) { return shell.motionDockTop_; }
  static int MotionFrame(const EditorShell& shell) { return shell.motionFrame_; }
  static Box2d MotionActionRect(const EditorShell& shell) { return shell.motionActionRect_; }
  static std::optional<Box2d> CanvasTimelineControlRect(const EditorShell& shell) {
    return shell.canvasTimelineControlScreenRect();
  }
  static const std::vector<MotionHandle>& StageHandles(const EditorShell& shell) {
    return shell.motionHandles_;
  }
  static void ToggleMotionTimeline(EditorShell& shell) { shell.toggleMotionTimeline(); }
  static void SeekMotionFrame(EditorShell& shell, int frame) { shell.seekMotionFrame(frame); }
  static void ToggleMotionPlayback(EditorShell& shell) { shell.toggleMotionPlayback(); }
  static void SetMotionLoop(EditorShell& shell, bool loop) { shell.motionLoop_ = loop; }
  static void SetMotionRecording(EditorShell& shell, bool recording) {
    shell.motionRecording_ = recording;
  }
  static bool HitsActiveMotionTarget(const EditorShell& shell, const Vector2d& documentPoint) {
    return shell.hitActiveMotionTarget(documentPoint);
  }
  static void SelectMotionTarget(EditorShell& shell, svg::SVGElement target) {
    shell.selectMotionTarget(std::move(target));
  }
  static void TickMotionPreviewForTesting(EditorShell& shell, double nowSeconds) {
    shell.tickAnimationPreview(nowSeconds);
  }
  static void SetPreviewClockForTesting(EditorShell& shell, double startSeconds, double lastTime) {
    shell.animationPreviewStartSeconds_ = startSeconds;
    shell.animationPreviewLastTime_ = lastTime;
  }

  static void SetSidebarSnapshotRefreshPending(EditorShell& shell, bool pending) {
    shell.sidebarSnapshotRefreshPending_ = pending;
  }

  static bool SidebarSnapshotRefreshPending(const EditorShell& shell) {
    return shell.sidebarSnapshotRefreshPending_;
  }

  static void InstallFramePresentation(EditorShell& shell,
                                       std::shared_ptr<const FramePresentation> frame) {
    shell.installFramePresentation(std::move(frame));
  }

  static bool InteractionWorkerBusyForStats(const EditorShell& shell) {
    return shell.interactionWorkerBusyForStats();
  }

  static bool HasPendingRenderWorkForIdleStats(const EditorShell& shell) {
    return shell.hasPendingRenderWorkForIdleStats();
  }

  static FormatBarFontPreview FontPreviewForFamily(EditorShell& shell, std::string_view family) {
    return shell.fontPreviewForFamily(family);
  }

  static std::size_t CachedFontPreviewCount(const EditorShell& shell) {
    return shell.fontPreviewBitmaps_.size();
  }

  static std::vector<svg::FontFaceDependency> FontPreviewDependencies(const EditorShell& shell,
                                                                      std::string_view family) {
    const auto it = shell.fontPreviewIdentities_.find(std::string(family));
    return it == shell.fontPreviewIdentities_.end() ? std::vector<svg::FontFaceDependency>{}
                                                    : it->second.dependencies;
  }

  static SampleThumbnailRenderResult PendingSampleFontResult(EditorShell& shell,
                                                             svg::FontFaceDependency dependency,
                                                             std::uint64_t wakeRevision) {
    shell.showSamplePicker_ = true;
    shell.visibleSamplePreviewIndices_.insert(0);
    shell.sampleThumbnailInFlightIndex_ = 0;
    return {.kind = AuxiliaryPreviewKind::Sample,
            .key = 0,
            .taskGeneration = shell.previewTaskGeneration_,
            .fontWakeRevision = wakeRevision,
            .fontDependencies = {std::move(dependency)},
            .outcome = SampleThumbnailRenderOutcome::FontsPending};
  }

  static void ConsumePreviewResult(EditorShell& shell, SampleThumbnailRenderResult result) {
    shell.handleAuxiliaryPreviewResult(std::move(result));
  }

  static void RetryPendingFontPreviews(EditorShell& shell) { shell.retryPendingFontPreviews(); }
  static void UpdateVisiblePreviewTasks(EditorShell& shell) { shell.updateVisiblePreviewTasks(); }
  static void CancelPreviews(EditorShell& shell) { shell.cancelSampleThumbnailGeneration(); }
  static std::size_t PendingSampleFontCount(const EditorShell& shell) {
    return shell.waitingSamplePreviews_.size();
  }
  static std::size_t FinishedSampleCount(const EditorShell& shell) {
    return shell.finishedSamplePreviewIndices_.size();
  }

  static void RememberOutputFonts(EditorShell& shell,
                                  std::span<const svg::FontFaceDependency> dependencies) {
    shell.rememberOutputFontDemand(dependencies);
  }
  static void DrainOutputFonts(EditorShell& shell) { shell.drainOutputFontDemand(); }
  static std::size_t OutputFontDemandCount(const EditorShell& shell) {
    return shell.outputFontDemand_.size();
  }

  static bool TryOpenPath(EditorShell& shell, std::string_view path, std::string* error) {
    return shell.tryOpenPath(path, error);
  }

  static void SetShowSamplePicker(EditorShell& shell, bool visible) {
    shell.showSamplePicker_ = visible;
  }

  static void CaptureSampleThumbnailPixelsForTesting(EditorShell& shell) {
    shell.captureSampleThumbnailPixelsForTesting_ = true;
  }

  static bool ShowSamplePicker(const EditorShell& shell) { return shell.showSamplePicker_; }

  static void RequestNewDocument(EditorShell& shell) { shell.requestNewDocument(); }

  static void SetSessionRecordingNotice(EditorShell& shell, std::string notice) {
    shell.sessionRecordingNotice_ = std::move(notice);
  }

  static void RenderPasteError(EditorShell& shell) { shell.renderPasteError(); }

  static std::optional<float> NextPasteErrorWake(const EditorShell& shell) {
    return shell.nextPasteErrorWake();
  }

  static std::size_t SampleThumbnailCursor(const EditorShell& shell) {
    return shell.sampleThumbnailGenerationCursor_;
  }

  static std::size_t VisibleSamplePreviewCount(const EditorShell& shell) {
    return shell.visibleSamplePreviewIndices_.size();
  }

  static std::size_t SampleThumbnailSlotCount(const EditorShell& shell) {
    return shell.sampleThumbnailBitmaps_.size();
  }

  static std::size_t SampleThumbnailGeneratedCount(const EditorShell& shell) {
    return static_cast<std::size_t>(std::ranges::count(shell.sampleThumbnailReady_, true));
  }

  static SamplePickerThumbnail SampleThumbnailForCard(EditorShell& shell, std::size_t index) {
    bool registrationAvailable = true;
    return shell.sampleThumbnailForCard(index, registrationAvailable);
  }

  static std::optional<svg::RendererBitmap> SampleThumbnailBitmap(const EditorShell& shell,
                                                                  std::size_t index) {
    return shell.sampleThumbnailBitmaps_.at(index);
  }

  static bool TrySavePath(EditorShell& shell, std::string_view path, std::string* error) {
    return shell.trySavePath(path, error);
  }

  static void RequestRevert(EditorShell& shell) { shell.requestRevert(); }

  static bool TryApplyGroupOperation(EditorShell& shell, bool ungroup) {
    return shell.tryApplyGroupOperation(ungroup);
  }

  static void QueueSampleLoad(EditorShell& shell, std::string sampleId) {
    shell.queuePendingSampleLoad(std::move(sampleId));
    shell.showSamplePicker_ = true;
  }

  static void ProcessPendingSampleLoad(EditorShell& shell) { shell.processPendingSampleLoad(); }

  static std::string_view PendingSampleLoad(const EditorShell& shell) {
    return shell.pendingSampleLoadId_;
  }

  static bool PendingSampleLoadNeedsConfirmation(const EditorShell& shell) {
    return shell.pendingSampleLoadNeedsConfirmation_;
  }

  static void ConfirmPendingSampleLoadDiscard(EditorShell& shell) {
    shell.confirmPendingSampleLoadDiscard();
  }

  static void ResetFileDialogInput(EditorShell& shell) { shell.resetFileDialogInput(); }

  static void StageBrowserSave(EditorShell& shell) {
    shell.browserSavedSource_ = std::string(shell.app_.document().document().source());
    shell.browserSaveSessionId_ = shell.documentSessionId_;
    shell.browserSavedFrameVersion_ = shell.app_.document().currentFrameVersion();
  }

  static void CompleteBrowserSave(
      EditorShell& shell, BrowserFileDialog::Status status = BrowserFileDialog::Status::Success) {
    shell.consumeBrowserFileResult(BrowserFileDialog::Result{
        .operation = BrowserFileDialog::Operation::Write,
        .status = status,
        .name = "saved.svg",
    });
  }

  static void RequestSave(EditorShell& shell) { shell.requestSave(); }

  static void RequestSaveAs(EditorShell& shell, std::string error = std::string()) {
    shell.requestSaveAs(std::move(error));
  }

  static void QueueNativeSaveSelection(EditorShell& shell, std::string path) {
    shell.queueNativeSaveSelection(std::move(path));
  }

  static NativeSaveOutcome TryPendingNativeSave(EditorShell& shell, std::string* error) {
    return shell.tryPendingNativeSave(error);
  }

  static std::optional<std::string> PendingNativeSavePath(const EditorShell& shell) {
    return shell.pendingNativeSavePath_;
  }

  static void ExpirePendingNativeSave(EditorShell& shell) {
    shell.pendingNativeSaveDeadline_ = std::chrono::steady_clock::now() - std::chrono::seconds(1);
  }

  static void RequestExportViewportSvg(EditorShell& shell, bool includeOverlay,
                                       std::string error = std::string()) {
    shell.requestExportViewportSvg(includeOverlay, std::move(error));
  }

  static bool TryExportViewportSvgToPath(EditorShell& shell, std::string_view path,
                                         std::string* error) {
    return shell.trySaveDialogPath(path, error);
  }

  static bool CanUseRecordingControls(const EditorShell& shell) {
    return shell.supportsSessionRecordingControls();
  }

  static void OpenRecordingToolbar(EditorShell& shell) {
    shell.applyMenuActions(MenuBarActions{.openSessionRecording = true});
  }

  static bool CountingDown(const EditorShell& shell) {
    return shell.sessionCountdownEnd_.has_value();
  }

  static bool RecordedLoupe(const EditorShell& shell) {
    return shell.sessionRecording_.toSvg(std::chrono::milliseconds(1000)).find("#1a1d22f6") !=
           std::string::npos;
  }
  static bool SessionHasFrame(const EditorShell& shell) { return !shell.sessionRecording_.empty(); }

  static void ExportSessionRecording(EditorShell& shell) { shell.requestExportSessionRecording(); }

  static bool PendingViewportExport(const EditorShell& shell) {
    return shell.saveTarget_ == EditorShell::SaveTarget::Viewport ||
           shell.saveTarget_ == EditorShell::SaveTarget::ViewportWithOverlay;
  }

  static bool PendingViewportExportOverlay(const EditorShell& shell) {
    return shell.saveTarget_ == EditorShell::SaveTarget::ViewportWithOverlay;
  }

  static bool OpenFileModalRequested(const EditorShell& shell) {
    return shell.dialogPresenter_.openFileModalRequested();
  }

  static bool SaveFileModalRequested(const EditorShell& shell) {
    return shell.dialogPresenter_.saveFileModalRequested();
  }

  static bool AboutPopupRequested(const EditorShell& shell) {
    return shell.dialogPresenter_.aboutPopupRequested();
  }

  static void MaybeLogResourceDiagnostics(EditorShell& shell, const FrameCostBreakdown& frameCost) {
    shell.maybeLogResourceDiagnostics(frameCost);
  }

  static void MaybeLogFrameMissTelemetry(EditorShell& shell, const FrameCostBreakdown& frameCost) {
    shell.maybeLogFrameMissTelemetry(frameCost);
  }

  static bool HighlightSelectionSourceIfNeeded(EditorShell& shell) {
    return shell.highlightSelectionSourceIfNeeded();
  }

  static void UpdateSourceFocusView(EditorShell& shell, bool scrollToSelection) {
    shell.updateSourceFocusView(scrollToSelection);
  }

  static void SetSourceFocusMode(EditorShell& shell, bool enabled) {
    shell.setSourceFocusMode(enabled);
  }

  static void SetSourcePaneVisible(EditorShell& shell, bool visible) {
    shell.setSourcePaneVisible(visible);
    shell.sourcePaneRevealProgress_ = visible ? 1.0f : 0.0f;
  }

  static void RevealSourceRange(EditorShell& shell, SourceByteRange byteRange) {
    shell.revealSourceRange(byteRange);
  }

  static void StageReadyStyleAnnotationsForCurrentSource(EditorShell& shell) {
    std::promise<DetachedStyleSourceAnnotations> promise;
    promise.set_value(DetachedStyleSourceAnnotations{.valid = true});
    shell.styleSourceAnnotationsFuture_ = promise.get_future();
    shell.styleSourceAnnotationPendingDocumentGeneration_ =
        shell.app_.document().documentGeneration();
    shell.styleSourceAnnotationPendingSourceVersion_ =
        shell.app_.document().document().sourceVersion();
    shell.styleSourceDecorationsValid_ = false;
  }

  static void UpdateSourceStyleDecorations(EditorShell& shell) {
    shell.updateSourceStyleDecorations();
  }

  static void UpdateSourceHoverPreview(EditorShell& shell) { shell.updateSourceHoverPreview(); }

  static void RefreshReferenceHighlightSummaryIfNeeded(EditorShell& shell) {
    shell.refreshReferenceHighlightSummaryIfNeeded();
  }

  static void ApplyReferenceHighlightPreview(EditorShell& shell) {
    shell.applyReferenceHighlightPreview();
  }

  static void SetReferenceHighlightChipHovered(EditorShell& shell, bool hovered) {
    shell.setReferenceHighlightChipHovered(hovered);
  }

  static void SetReferenceHighlightActive(EditorShell& shell, bool active) {
    shell.referenceHighlightActive_ = active;
  }

  static Box2d CanvasZoomControlRect(const EditorShell& shell) {
    return shell.canvasZoomControlScreenRect();
  }

  static void ConfigureViewport(EditorShell& shell, const Box2d& documentViewBox) {
    shell.interactionController_.updatePaneLayout(Vector2d(20.0, 30.0), Vector2d(400.0, 260.0),
                                                  documentViewBox);
    (void)shell.interactionController_.resetToActualSize();
  }

  static RenderWorker& Renderer(EditorShell& shell) {
    return shell.renderCoordinator_.renderWorker();
  }
  static RenderWorker& BeginDelayedRender(EditorShell& shell, std::chrono::milliseconds delay) {
    RenderWorker& renderer = shell.renderCoordinator_.renderWorker();
    renderer.setReplayRenderDelayForTesting(delay);
    shell.renderCoordinator_.maybeRequestRender(
        shell.app_, shell.selectTool_, shell.interactionController_.viewport(), &shell.textures_);
    return renderer;
  }

  /// Start a render that holds before it takes the document, so the renderer stays busy until
  /// `ReleaseHeldRender`.
  static RenderWorker& BeginHeldRender(EditorShell& shell) {
    RenderWorker& renderer = shell.renderCoordinator_.renderWorker();
    renderer.setReplayDocumentAccessBlockedForTesting(true);
    shell.renderCoordinator_.maybeRequestRender(
        shell.app_, shell.selectTool_, shell.interactionController_.viewport(), &shell.textures_);
    return renderer;
  }

  /// Run @p edit as a popup edit of control @p valueControl, deferred while the popup cannot edit.
  static void RunPaintPopupEdit(EditorShell& shell, std::function<void()> edit,
                                ImGuiID valueControl) {
    shell.runPaintPopupEdit(std::move(edit), valueControl);
  }

  static void FlushPaintPopupEdit(EditorShell& shell) { shell.flushPaintPopupEdit(); }

  /// Set how many flush rounds a forced popup run gives queued edits before it leaves them.
  static void SetForcedPaintPopupFlushRounds(EditorShell& shell, int rounds) {
    shell.forcedPaintPopupFlushRounds_ = rounds;
  }

  static const std::string& PaintPopupNotice(const EditorShell& shell) {
    return shell.paintPopupNotice_;
  }

  static void RefreshSelectionBoundsCache(EditorShell& shell) {
    shell.renderCoordinator_.refreshSelectionBoundsCache(shell.app_);
  }

  static bool FlushQueuedMutationAndRefreshOverlay(EditorShell& shell) {
    return shell.flushQueuedMutationAndRefreshOverlay();
  }

  static std::size_t DisplayedSelectionBoundsCount(const EditorShell& shell) {
    return shell.renderCoordinator_.selectionBoundsCache().displayedBoundsDoc.size();
  }

  static bool ImmediateChromePlanProduced(const EditorShell& shell) {
    return shell.immediateChromePlanProduced_;
  }

  static std::size_t SelectionChromePathCount(const EditorShell& shell) {
    const std::optional<SelectionChromeSnapshot>& snapshot =
        shell.renderCoordinator_.immediateOverlaySnapshot();
    return snapshot.has_value() ? snapshot->paths.size() : 0u;
  }

  static std::optional<Box2d> SelectionChromeFirstBoundsDoc(const EditorShell& shell) {
    const std::optional<SelectionChromeSnapshot>& snapshot =
        shell.renderCoordinator_.immediateOverlaySnapshot();
    return snapshot.has_value() && !snapshot->aabbsDoc.empty()
               ? std::optional<Box2d>(snapshot->aabbsDoc.front())
               : std::nullopt;
  }

  static std::uint64_t DisplayedDocVersion(const EditorShell& shell) {
    return shell.renderCoordinator_.displayedDocVersion();
  }

  static bool SamplePresentationPending(const EditorShell& shell) {
    return shell.samplePresentationPending_;
  }

  static std::string_view ActiveSampleId(const EditorShell& shell) { return shell.activeSampleId_; }

  static std::optional<std::uint64_t> ImmediateOverlayDocumentVersion(const EditorShell& shell) {
    return shell.renderCoordinator_.immediateOverlayDocumentVersionForDiagnostics();
  }

  static RenderCoordinator& Coordinator(EditorShell& shell) { return shell.renderCoordinator_; }

  static void HoldRenderResultsForPolls(EditorShell& shell, int polls) {
    shell.renderCoordinator_.renderWorker().setReplayResultHoldFramesForTesting(polls);
  }

  static std::vector<svg::SVGElement> ReferenceHighlightElements(const EditorShell& shell) {
    return shell.referenceHighlightElements();
  }

  static std::vector<svg::SVGElement> CombinedSourcePreviewElements(const EditorShell& shell) {
    return shell.combinedSourcePreviewElements();
  }

  static std::optional<StyleFocus> StyleFocusAtSourceOffset(EditorShell& shell,
                                                            std::size_t sourceOffset) {
    return shell.styleFocusAtSourceOffset(sourceOffset);
  }

  static std::optional<StyleFocus> StyleFocusAtSourceCursor(EditorShell& shell) {
    return shell.styleFocusAtSourceCursor();
  }

  static void ApplyPendingDocumentSpaceReplayInput(EditorShell& shell) {
    shell.applyPendingDocumentSpaceReplayInputForTesting();
  }

  static void ApplyReplayAction(EditorShell& shell, const repro::ReproAction& action) {
    shell.applyReplayActionForTesting(action);
  }

  static void ApplyStyleFocus(EditorShell& shell, StyleFocus styleFocus) {
    shell.applyStyleFocus(std::move(styleFocus));
  }

  static void ApplySourcePartition(EditorShell& shell, FocusPartition partition) {
    shell.applySourcePartition(std::move(partition));
  }

  static void OpenRenderPaneContextMenu(EditorShell& shell, const Vector2d& documentPoint) {
    shell.openRenderPaneContextMenu(documentPoint);
  }

  static void RenderRenderPaneContextMenu(EditorShell& shell) {
    shell.renderRenderPaneContextMenu();
  }

  static std::vector<SourceByteRange> SourceHoverRangesForElements(
      const EditorShell& shell, const std::vector<svg::SVGElement>& elements) {
    return shell.sourceHoverRangesForElements(elements);
  }

  static std::optional<Box2d> SelectionSizeChipScreenRect(EditorShell& shell,
                                                          std::string_view label,
                                                          const Vector2d& anchor) {
    return shell.selectionSizeChipScreenRect(
        label, anchor, shell.interactionController_.viewport().imageScreenRect());
  }

  static ImFont* SelectionChipFont(EditorShell& shell) {
    return shell.uiFontBold_ != nullptr ? shell.uiFontBold_ : ImGui::GetFont();
  }

  static std::optional<Box2d> ReferenceHighlightChipScreenRect(EditorShell& shell,
                                                               std::string_view label) {
    return shell.referenceHighlightChipScreenRect(label);
  }

  static std::optional<Vector2d> SelectionChipAnchorScreen(
      EditorShell& shell,
      std::optional<SelectTool::ActiveGesturePreview> activeGesturePreview = std::nullopt) {
    const std::optional<EditorShell::SelectionChipBounds> bounds =
        shell.selectionChipBounds(activeGesturePreview);
    if (!bounds.has_value()) {
      return std::nullopt;
    }

    return bounds->chipAnchorScreen;
  }

  static std::optional<Box2d> SelectionChipScreenBounds(
      EditorShell& shell,
      std::optional<SelectTool::ActiveGesturePreview> activeGesturePreview = std::nullopt) {
    const std::optional<EditorShell::SelectionChipBounds> bounds =
        shell.selectionChipBounds(activeGesturePreview);
    if (!bounds.has_value()) {
      return std::nullopt;
    }

    return bounds->screenBounds;
  }

  static Box2d ToolPaletteScreenRect(EditorShell& shell, const ImVec2& paneOrigin,
                                     const ImVec2& contentRegion) {
    return shell.toolPaletteScreenRect(paneOrigin, contentRegion);
  }

  static bool CanvasHasSelectableElements(EditorShell& shell) {
    return shell.canvasHasSelectableElements();
  }

  static void SelectAllCanvasElements(EditorShell& shell) { shell.selectAllCanvasElements(); }

  static bool SelectionIsAllText(const EditorShell& shell) { return shell.selectionIsAllText(); }

  static void ConvertSelectedTextToOutlines(EditorShell& shell) {
    shell.convertSelectedTextToOutlines();
  }

  static const std::string& LastConvertTextError(const EditorShell& shell) {
    return shell.lastConvertTextError_;
  }

  static void RenderStructuredCssInspector(EditorShell& shell) {
    shell.renderStructuredCssInspector();
  }

  static void UndoStructuredCss(EditorShell& shell) {
    shell.applyMenuHistoryActions(MenuBarActions{.undo = true}, /*sourcePaneFocused=*/false);
    std::ignore = shell.app_.flushFrame();
    shell.documentSyncController_.applyPendingWritebacks(shell.app_, shell.selectTool_,
                                                         shell.textEditor_);
  }

  static ImVec2 SourceLinePoint(const EditorShell& shell, int line, bool gutter) {
    const auto& source = shell.textEditor_;
    return {source.uiCursorPos_.x + source.textStart_ +
                (gutter ? -8.0f * source.uiScale_ : source.charAdvance_.x),
            source.uiCursorPos_.y + (static_cast<float>(line) + 0.5f) * source.charAdvance_.y};
  }

  static void RenderSourcePane(EditorShell& shell, float paneOriginY, float paneHeight,
                               float paneWidth, ImFont* codeFont) {
    shell.renderSourcePane(/*paneOriginX=*/0.0f, paneOriginY, paneHeight, paneWidth, codeFont);
  }

  static void RenderRenderPane(EditorShell& shell, const Vector2d& renderPaneOrigin,
                               const Vector2d& renderPaneSize, ImGuiWindowFlags paneFlags) {
    // INVARIANT: Position the standalone Render window explicitly because this test has no
    // DockSpace.
    ImGui::SetNextWindowPos(
        ImVec2(static_cast<float>(renderPaneOrigin.x), static_cast<float>(renderPaneOrigin.y)),
        ImGuiCond_Always);
    ImGui::SetNextWindowSize(
        ImVec2(static_cast<float>(renderPaneSize.x), static_cast<float>(renderPaneSize.y)),
        ImGuiCond_Always);
    shell.renderRenderPane(paneFlags | ImGuiWindowFlags_NoSavedSettings);
  }

  static void RenderFillStrokeToolbarWidget(EditorShell& shell) {
    shell.renderFillStrokeToolbarWidget();
  }
  static const PaintPopupController& PaintPopup(const EditorShell& shell) {
    return shell.paintPopup_;
  }
  static Box2d PaintRampRect(const EditorShell& shell) { return shell.paintRampRect_; }
  static void PollAuxiliaryPreviewResult(EditorShell& shell) { shell.pollAuxiliaryPreviewResult(); }
  static bool GradientRampPreviewSettled(const EditorShell& shell) {
    return shell.gradientRampPreview_.has_value() && !shell.gradientRampInFlight_.has_value();
  }
  static bool GradientRampPreviewInFlight(const EditorShell& shell) {
    return shell.gradientRampInFlight_.has_value();
  }
  /// Texture of the landed ramp preview, uploading it if needed.
  static ImTextureID GradientRampPreviewTexture(EditorShell& shell) {
    if (!shell.gradientRampPreview_.has_value()) {
      return ImTextureID{};
    }
    return shell.gradientRampTextures_
        .uploadThumbnail(shell.gradientRampPreview_->key, shell.gradientRampPreview_->bitmap)
        .texture;
  }
  /// Answer the ramp preview on the auxiliary lane with a render error.
  static void FailGradientRampPreview(EditorShell& shell) {
    ASSERT_TRUE(shell.gradientRampInFlight_.has_value());
    SampleThumbnailRenderResult result;
    result.kind = AuxiliaryPreviewKind::GradientRamp;
    result.key = *shell.gradientRampInFlight_;
    result.taskGeneration = shell.previewTaskGeneration_;
    result.outcome = SampleThumbnailRenderOutcome::RenderError;
    shell.handleAuxiliaryPreviewResult(std::move(result));
  }

  static std::uint64_t ToolbarLiveSelectionIdentityReads(const EditorShell& shell) {
    return shell.toolbarLiveSelectionIdentityReadsForTesting_;
  }

  static void RenderToolPalette(EditorShell& shell, const ImVec2& paneOrigin,
                                const ImVec2& contentRegion) {
    shell.renderToolPalette(paneOrigin, contentRegion);
  }

  static void RenderSourcePaneSplitter(EditorShell& shell, float windowWidth, float paneOriginY,
                                       float paneHeight, float sourcePaneWidth) {
    shell.renderSourcePaneSplitter(windowWidth, paneOriginY, paneHeight, sourcePaneWidth);
  }

  static void RenderLayerPanelContents(EditorShell& shell) { shell.renderLayerPanelContents(); }

  static void RenderEditingScopeBreadcrumb(EditorShell& shell) {
    shell.renderEditingScopeBreadcrumb();
  }

  static bool ExitEditingScope(EditorShell& shell) { return shell.exitEditingScope(); }

  static bool EditPaintDefinition(EditorShell& shell) { return shell.editPaintDefinition(); }

  static void RefreshPaintPopup(EditorShell& shell, PaintProperty property) {
    shell.paintPopup_.refresh(shell.app_, property);
  }

  static void RenderReferenceHighlightChip(EditorShell& shell) {
    shell.renderReferenceHighlightChip();
  }

  static void RenderSelectionSizeChip(
      EditorShell& shell, const SelectionTransformHandleIntent& hoverTransformIntent,
      const std::optional<SelectTool::ActiveGesturePreview>& activeGesturePreview) {
    shell.renderSelectionSizeChip(hoverTransformIntent, activeGesturePreview);
  }

  static void ApplyMenuActions(EditorShell& shell, const MenuBarActions& actions) {
    shell.applyMenuActions(actions);
  }

  static void ApplyMenuHistoryActions(EditorShell& shell, const MenuBarActions& actions,
                                      bool sourcePaneFocused) {
    shell.applyMenuHistoryActions(actions, sourcePaneFocused);
  }

  static void UseInMemoryShapeClipboard(EditorShell& shell) {
    shell.shapeClipboard_ = std::make_unique<InMemoryClipboard>();
  }

  static void ClearShapeClipboard(EditorShell& shell) { shell.shapeClipboard_.reset(); }

  static void SetShapeClipboardText(EditorShell& shell, std::string_view text) {
    ASSERT_NE(shell.shapeClipboard_, nullptr);
    shell.shapeClipboard_->setText(text);
  }

  static std::string ShapeClipboardText(const EditorShell& shell) {
    return shell.shapeClipboard_ != nullptr ? shell.shapeClipboard_->getText() : std::string();
  }

  static bool ShapeClipboardHasText(const EditorShell& shell) {
    return shell.shapeClipboard_ != nullptr && shell.shapeClipboard_->hasText();
  }

  static void CopySelectedShapesToClipboard(EditorShell& shell) {
    shell.copySelectedShapesToClipboard();
  }

  static void CutSelectedShapesToClipboard(EditorShell& shell) {
    shell.cutSelectedShapesToClipboard();
  }

  static void PasteShapesFromClipboard(EditorShell& shell, bool inFront) {
    shell.pasteShapesFromClipboard(inFront);
  }

  static void HandleGlobalShortcuts(EditorShell& shell) {
    // INVARIANT: Direct shortcut-dispatch tests must populate the same idle-frame snapshots that
    // runFrame establishes before dispatch.
    shell.cachedCanvasHasSelectableElements_ = shell.canvasHasSelectableElements();
    shell.cachedSelectionIsAllText_ = shell.selectionIsAllText();
    shell.handleGlobalShortcuts();
  }

  static std::size_t XrayCandidateCount(const EditorShell& shell) {
    return shell.xray_.candidates.size();
  }

  static bool XrayMatchesIdentityOffset(const EditorShell& shell, std::uint64_t generationOffset,
                                        std::uint64_t versionOffset) {
    const PresentationIdentity identity{
        .documentGeneration = shell.xray_.generation + generationOffset,
        .version = shell.xray_.version + versionOffset,
    };
    return shell.xrayPresentationMatches(identity);
  }

  static bool ActiveToolIsDirectSelect(const EditorShell& shell) {
    return shell.activeTool_ == ToolId::DirectSelect;
  }

  static bool ActiveToolIsSelect(const EditorShell& shell) {
    return shell.activeTool_ == ToolId::Select;
  }

  static bool ActiveToolIsPen(const EditorShell& shell) { return shell.activeTool_ == ToolId::Pen; }

  static bool ActiveToolIsText(const EditorShell& shell) {
    return shell.activeTool_ == ToolId::Text;
  }

  static bool ActiveToolIsEyedropper(const EditorShell& shell) {
    return shell.activeTool_ == ToolId::Eyedropper;
  }

  static ToolId ActiveTool(const EditorShell& shell) { return shell.activeTool_; }

  static bool ToolDragActive(const EditorShell& shell) { return shell.dragTool() != nullptr; }

  static bool PenIsDrafting(const EditorShell& shell) { return shell.penTool_.isDrafting(); }

  static std::optional<svg::SVGElement> LockedRejectionFlashElement(const EditorShell& shell) {
    const std::optional<SelectTool::LockedRejectionFlash> flash =
        shell.selectTool_.lockedRejectionFlash();
    return flash.has_value() ? std::make_optional(flash->element) : std::nullopt;
  }

  static bool ActiveToolIsBone(const EditorShell& shell) {
    return shell.activeTool_ == ToolId::Bone;
  }

  static void SeedBoneRigDraft(EditorShell& shell) {
    shell.boneRigDraft_ = BoneRigDraft{
        .startDoc = Vector2d(10.0, 10.0), .endDoc = Vector2d(30.0, 10.0), .active = true};
  }

  static bool HasBoneRigDraft(const EditorShell& shell) { return shell.boneRigDraft_.has_value(); }

  static RotateCursorSet& CursorSet(EditorShell& shell) { return shell.rotateCursorSet_; }

  static bool ArmEyedropper(EditorShell& shell, bool stroke) {
    return shell.armEyedropper(stroke ? EditorShell::PaintTarget::Stroke
                                      : EditorShell::PaintTarget::Fill);
  }

  static void CancelEyedropper(EditorShell& shell, bool restorePreviousTool) {
    shell.cancelEyedropper(restorePreviousTool);
  }

  static void ApplySampledColor(EditorShell& shell, bool stroke, const css::RGBA& color) {
    shell.applyPaintColor(
        stroke ? EditorShell::PaintTarget::Stroke : EditorShell::PaintTarget::Fill, color,
        /*recordUndo=*/true);
  }

  static bool EyedropperTargetsStroke(const EditorShell& shell) {
    return shell.eyedropperTarget_ == EditorShell::PaintTarget::Stroke;
  }

  static bool ActivePaintTargetIsStroke(const EditorShell& shell) {
    return shell.activePaintTarget_ == EditorShell::PaintTarget::Stroke;
  }

  static bool EyedropperCaptureEnabled(const EditorShell& shell) {
    return shell.renderCoordinator_.documentPixelCaptureEnabled();
  }

  static void RestartEyedropperCapture(EditorShell& shell) {
    shell.renderCoordinator_.setDocumentPixelCaptureEnabled(false);
    shell.renderCoordinator_.setDocumentPixelCaptureEnabled(true);
  }

  static bool EyedropperCaptureRequestPending(const EditorShell& shell) {
    return shell.renderCoordinator_.requestedPixelCapture_.has_value();
  }

  static void SetExpiredEyedropperCanvasCommitWake(EditorShell& shell) {
    shell.renderCoordinator_.pixelCaptureCanvasCommitDue_ =
        shell.renderCoordinator_.schedulingNow() - std::chrono::milliseconds(1);
  }

  static void ExpireViewportSettleWake(EditorShell& shell) {
    shell.viewportInitialized_ = true;
    shell.showSamplePicker_ = false;
    shell.samplePresentationPending_ = false;
    shell.renderCoordinator_.viewportSettleDue_ =
        shell.renderCoordinator_.schedulingNow() - std::chrono::milliseconds(1);
  }

  static void QueueIdleRenderRefresh(EditorShell& shell) { shell.queueIdleRenderRefreshIfNeeded(); }

  static void PrepareZoomedOverviewInfillWithoutOverview(EditorShell& shell) {
    shell.viewportInitialized_ = true;
    shell.showSamplePicker_ = false;
    shell.samplePresentationPending_ = false;
    shell.interactionController_.updatePaneLayout(Vector2d(20.0, 30.0), Vector2d(400.0, 260.0),
                                                  Box2d::FromXYWH(0.0, 0.0, 100.0, 100.0));
    shell.interactionController_.viewport().zoom = 8.0;
  }

  static bool NeedsOverviewInfill(EditorShell& shell) {
    return shell.renderCoordinator_.needsOverviewInfillForViewport(
        shell.app_, shell.interactionController_.viewport().rasterViewport(),
        shell.selectTool_.activeDragPreview().has_value(), &shell.textures_);
  }

  static std::optional<float> ViewportRenderWake(EditorShell& shell) {
    return shell.nextViewportRenderWakeSeconds();
  }

  static bool EyedropperCanvasCommitWakePending(const EditorShell& shell) {
    return shell.renderCoordinator_.pixelCaptureCanvasCommitDue_.has_value();
  }

  static const DocumentPixelCapture* PixelCapture(const EditorShell& shell) {
    return shell.renderCoordinator_.documentPixelCaptureFor(shell.app_,
                                                            shell.viewportForReadback());
  }

  static bool TextToolIsEditing(const EditorShell& shell) { return shell.textTool_.isEditing(); }

  static bool FormatBarShouldShow(const EditorShell& shell) { return shell.formatBarShouldShow(); }

  static FormatBarState ComputeFormatBarState(EditorShell& shell) {
    return shell.computeFormatBarState();
  }

  static void ApplyFormatBarActions(EditorShell& shell, const FormatBarState& state,
                                    const FormatBarActions& actions) {
    shell.applyFormatBarActions(state, actions);
  }

  static bool CommitTextEditing(EditorShell& shell) { return shell.textTool_.commit(shell.app_); }

  static void ToggleTextBold(EditorShell& shell) { shell.textTool_.toggleBold(shell.app_); }
  static void ToggleTextItalic(EditorShell& shell) { shell.textTool_.toggleItalic(shell.app_); }
  static void ToggleTextUnderline(EditorShell& shell) {
    shell.textTool_.toggleUnderline(shell.app_);
  }

  static std::size_t TextToolCaretIndex(const EditorShell& shell) {
    return shell.textTool_.caretIndex();
  }

  static SelectionChromeDetail SelectionChromeDetailForActiveTool(const EditorShell& shell) {
    return shell.selectionChromeDetailForActiveTool();
  }

  static bool PenToolIsDrafting(const EditorShell& shell) { return shell.penTool_.isDrafting(); }

  static std::shared_ptr<const Path> PenPreviewPath(const EditorShell& shell) {
    return shell.penTool_.previewPath();
  }

  static bool PenToolIsDraggingAnchor(const EditorShell& shell) {
    return shell.penTool_.isDraggingAnchor();
  }

  static const std::string& PenToolActivePathData(const EditorShell& shell) {
    return shell.penTool_.activePathData();
  }

  static bool PenDragFlushedThisFrame(const EditorShell& shell) {
    return shell.penDragFlushedThisFrame_;
  }

  static bool SelectToolIsDragging(const EditorShell& shell) {
    return shell.selectTool_.isDragging();
  }

  static bool SelectToolIsMarqueeing(const EditorShell& shell) {
    return shell.selectTool_.isMarqueeing();
  }

  static bool BeginSelectedShapeDrag(EditorShell& shell, const Vector2d& documentPoint,
                                     const Box2d& selectionBounds) {
    const std::array<Box2d, 1> bounds = {selectionBounds};
    return shell.selectTool_.tryStartRedragOnSelected(shell.app_, documentPoint, MouseModifiers{},
                                                      bounds);
  }

  static bool MoveSelectedShapeDrag(EditorShell& shell, const Vector2d& documentPoint) {
    shell.selectTool_.onMouseMove(shell.app_, documentPoint, /*buttonHeld=*/true);
    return shell.flushInteractiveDragMutationAndRequestRender();
  }

  static void UpdateSelectionDrag(EditorShell& shell) {
    shell.updateRenderPaneSelectionDrag(false,
                                        shell.interactionController_.viewport().pixelsPerDocUnit());
  }

  static void EndSelectedShapeDrag(EditorShell& shell, const Vector2d& documentPoint) {
    shell.selectTool_.onMouseUp(shell.app_, documentPoint);
  }

  static void BufferPendingClick(EditorShell& shell, const Vector2d& documentPoint,
                                 MouseModifiers modifiers = MouseModifiers{}) {
    shell.interactionController_.bufferPendingClick(documentPoint, modifiers);
  }

  static bool HasPendingClick(const EditorShell& shell) {
    return shell.interactionController_.pendingClick().has_value();
  }

  static bool RendererBusy(const EditorShell& shell) {
    return shell.renderCoordinator_.renderWorker().isBusy();
  }

  static int RenderRequestsPosted(const EditorShell& shell) {
    return shell.renderCoordinator_.lastFrameCostBreakdown().renderRequestsPosted;
  }

  static std::optional<RenderAttemptIdentity> LastPostedAttempt(const EditorShell& shell) {
    return RenderCoordinatorTestAccess::lastPostedAttempt(shell.renderCoordinator_);
  }

  static void SetPendingSelectClickStartSeconds(EditorShell& shell, double seconds) {
    shell.pendingSelectClickStartSeconds_ = seconds;
  }

  static bool RequestRenderAtEndOfFrame(const EditorShell& shell) {
    return shell.requestRenderAtEndOfFrame_;
  }

  static void ClearRequestRenderAtEndOfFrame(EditorShell& shell) {
    shell.requestRenderAtEndOfFrame_ = false;
  }

  static void ApplyDeferredRenderRequest(EditorShell& shell) { shell.applyDeferredRenderRequest(); }

  static void SetRequestRenderAtEndOfFrame(EditorShell& shell) {
    shell.requestRenderAtEndOfFrame_ = true;
  }

  static void RequestPresentationRefresh(EditorShell& shell) {
    shell.renderCoordinator_.requestPresentationRefresh();
  }

  static void RenderSidebars(EditorShell& shell) { shell.renderSidebars(); }

  static std::size_t VisibleLayerRowCount(const EditorShell& shell) {
    return shell.layersPanel_.visibleRowCount();
  }

  static const std::optional<LayersPanel::FooterLayout>& LayersFooterLayout(
      const EditorShell& shell) {
    return shell.layersPanel_.footerLayout();
  }

  static LayersPanel& Layers(EditorShell& shell) { return shell.layersPanel_; }

  static CompositorDebugPanel& DiagnosticPanel(EditorShell& shell) {
    return shell.compositorDebugPanel_;
  }

  static void SetShowCompositorDebugPanel(EditorShell& shell, bool value) {
    shell.showCompositorDebugPanel_ = value;
  }

  static bool ShowCompositorDebugPanel(const EditorShell& shell) {
    return shell.showCompositorDebugPanel_;
  }

  static PerfOverlayMode GetPerfOverlayMode(const EditorShell& shell) {
    return shell.perfOverlayMode_;
  }

  static void SetDockLayoutLocked(EditorShell& shell, bool value) {
    shell.dockLayoutLocked_ = value;
  }

  static bool DockLayoutLocked(const EditorShell& shell) { return shell.dockLayoutLocked_; }

  static void RequestDockLayoutReset(EditorShell& shell) { shell.dockLayoutResetRequested_ = true; }

  static bool DockLayoutResetRequested(const EditorShell& shell) {
    return shell.dockLayoutResetRequested_;
  }

  static const EditorAdaptiveUiLayout& AdaptiveUiLayout(const EditorShell& shell) {
    return shell.adaptiveUiLayout_;
  }

  static void SetAdaptiveUiLayout(EditorShell& shell, const EditorAdaptiveUiLayout& layout) {
    shell.adaptiveUiLayout_ = layout;
  }

  static void SetCompactPanelVisible(EditorShell& shell, bool visible) {
    shell.compactPanelVisible_ = visible;
  }

  static bool CompactPanelVisible(const EditorShell& shell) { return shell.compactPanelVisible_; }

  static bool CompactInspectorSheet(const EditorShell& shell) {
    return shell.compactInspectorSheet_;
  }

  static bool SourcePaneVisible(const EditorShell& shell) { return shell.sourcePaneVisible_; }
  static std::optional<Box2d> LoadFailureRevealButtonRect(const EditorShell& shell) {
    return shell.loadFailureRevealButtonRect_;
  }
  static float SourcePaneWidth(const EditorShell& shell) { return shell.sourcePaneWidth_; }
  static void SetSourcePaneWidth(EditorShell& shell, float value) {
    shell.sourcePaneWidth_ = value;
  }
  static bool SourceFocusMode(const EditorShell& shell) { return shell.sourceFocusMode_; }
  static bool SourceFocusOriginatedInStyle(const EditorShell& shell) {
    return shell.sourceFocusOriginatedInStyle_;
  }
  static bool SourceSelectionOriginatedInText(const EditorShell& shell) {
    return shell.sourceSelectionOriginatedInText_;
  }
  static void SetSourceSelectionOriginatedInText(EditorShell& shell, bool value) {
    shell.sourceSelectionOriginatedInText_ = value;
  }
  static bool PreserveSourceEditFocusCursor(const EditorShell& shell) {
    return shell.preserveSourceEditFocusCursor_;
  }
  static void SetPreserveSourceEditFocusCursor(EditorShell& shell, bool value) {
    shell.preserveSourceEditFocusCursor_ = value;
  }
  static const ReferenceHighlightSummary& ReferenceSummary(const EditorShell& shell) {
    return shell.referenceHighlightSummary_;
  }
  static bool ReferenceHighlightActive(const EditorShell& shell) {
    return shell.referenceHighlightActive_;
  }
  static bool ReferenceHighlightChipHovered(const EditorShell& shell) {
    return shell.referenceHighlightChipHovered_;
  }
  static bool StyleSourceDecorationsValid(const EditorShell& shell) {
    return shell.styleSourceDecorationsValid_;
  }
  static std::size_t StyleSourceContributionCount(const EditorShell& shell) {
    return shell.styleSourceContributions_.size();
  }
  static std::uint64_t StyleSourceDecorationDocumentGeneration(const EditorShell& shell) {
    return shell.styleSourceDecorationDocumentGeneration_;
  }
  static std::optional<Vector2d> RenderContextMenuDocumentPoint(const EditorShell& shell) {
    return shell.renderContextMenuDocumentPoint_;
  }
  static bool RenderContextMenuOpenRequested(const EditorShell& shell) {
    return shell.renderContextMenuOpenRequested_;
  }
  static bool RenderContextMenuHasHitElement(const EditorShell& shell) {
    return shell.renderContextMenuHitElement_.has_value();
  }
  static std::size_t LastReferenceHighlightSelectionSize(const EditorShell& shell) {
    return shell.lastReferenceHighlightSelection_.size();
  }
  static void NoteFrameDelta(EditorShell& shell, float deltaMs) {
    shell.interactionController_.noteFrameDelta(deltaMs);
  }
  static std::uint64_t ResourceDiagnosticsFrame(const EditorShell& shell) {
    return shell.resourceDiagnosticsFrame_;
  }
  static bool FrameMissTelemetryWriteErrorLogged(const EditorShell& shell) {
    return shell.frameMissTelemetryWriteErrorLogged_;
  }

#ifdef DONNER_EDITOR_WGPU
  static std::uint64_t UploadPresentationBitmapDeviceId(EditorShell& shell) {
    svg::RendererBitmap bitmap;
    bitmap.dimensions = Vector2i(1, 1);
    bitmap.rowBytes = 4u;
    bitmap.pixels = {0x11u, 0x22u, 0x33u, 0xFFu};
    RenderResult::CompositedTile tile;
    tile.id = "ui-device-probe";
    tile.kind = RenderResult::CompositedTile::Kind::Immediate;
    tile.generation = 1;
    tile.bitmapDimsPx = bitmap.dimensions;
    tile.rasterCanvasSize = bitmap.dimensions;
    tile.bitmapDimsDoc = Vector2d(1.0, 1.0);
    tile.bitmap = std::move(bitmap);
    RenderResult::CompositedPreview preview;
    preview.tiles.push_back(std::move(tile));
    shell.textures_.uploadComposited(preview);
    if (shell.textures_.tiles().size() != 1u ||
        shell.textures_.tiles().front().textureSnapshot == nullptr) {
      return 0;
    }
    const auto* snapshot = static_cast<const svg::RendererGeodeTextureSnapshot*>(
        shell.textures_.tiles().front().textureSnapshot.get());
    return snapshot->deviceId();
  }

  static GlTextureCache& ThumbnailTextures(EditorShell& shell) { return shell.thumbnailTextures_; }
  static GlTextureCache& SampleThumbnailTextures(EditorShell& shell) {
    return shell.sampleThumbnailTextures_;
  }

  static std::shared_ptr<const svg::RendererTextureSnapshot> RenderProbeThumbnail(
      EditorShell& shell) {
    const auto element = shell.app_.document().document().querySelector("#background");
    return element ? shell.layerThumbnailRenderer_.renderElement(*element, Vector2i(8, 8))
                         .textureSnapshot()
                   : nullptr;
  }

  static std::uint64_t RenderLayerThumbnailDeviceId(EditorShell& shell) {
    const std::optional<svg::SVGElement> element =
        shell.app_.document().document().querySelector("#background");
    if (!element.has_value()) {
      return 0;
    }
    const svg::RendererImage image =
        shell.layerThumbnailRenderer_.renderElement(*element, Vector2i(8, 8));
    if (image.textureSnapshot() == nullptr) {
      return 0;
    }
    const auto* snapshot =
        static_cast<const svg::RendererGeodeTextureSnapshot*>(image.textureSnapshot().get());
    return snapshot->deviceId();
  }
#endif
};

void RunShellFrame(gui::EditorWindow& window, EditorShell& shell) {
  window.beginFrame();
  shell.runFrame();
  window.endFrame();
}

/// Polls outstanding UI submissions until the window can admit another frame, or the hang guard
/// expires. Returns `Pending` only on expiry.
gui::EditorWindow::PresentationProgress WaitForPresentationSlot(gui::EditorWindow& window) {
  auto progress = window.pollDeferredPresentation();
  for (const tests::HangGuard guard;
       progress == gui::EditorWindow::PresentationProgress::Pending && guard.active();) {
    window.waitEventsTimeout(0.001);
    progress = window.pollDeferredPresentation();
  }
  return progress;
}

/// Waits until the next frame will be admitted. The window refuses a frame, and a readback of it
/// returns no pixels, while three earlier UI submissions are still running on the GPU; frames
/// without a readback do not wait for their own submission.
void ExpectPresentationSlot(gui::EditorWindow& window) {
  EXPECT_THAT(WaitForPresentationSlot(window),
              testing::AnyOf(testing::Eq(gui::EditorWindow::PresentationProgress::Idle),
                             testing::Eq(gui::EditorWindow::PresentationProgress::Ready)))
      << "Earlier UI submissions did not complete within the hang guard";
}

/// Runs one shell frame and reads back its framebuffer once the window can admit the frame.
/// @param contentOnly Whether the frame omits editor chrome, see
///   EditorShell::setContentOnlyCaptureForNextFrameForReplay.
svg::RendererBitmap CaptureShellFrame(gui::EditorWindow& window, EditorShell& shell,
                                      bool contentOnly = false) {
  ExpectPresentationSlot(window);
  if (contentOnly) {
    shell.setContentOnlyCaptureForNextFrameForReplay(true);
  }
  window.beginFrame();
  shell.runFrame();
  return window.endFrameAndReadPixels();
}

/**
 * Runs idle frames (no input, no document edit). After each one it waits until the render worker
 * has nothing in flight, so the next frame consumes whatever the previous one posted. A final frame
 * consumes the last result.
 *
 * Callers judge the frames by the coordinator's counters afterwards, so a frame that fails to post
 * is caught at once by frame state, not by a deadline. A caller keeps unrelated work, such as
 * background font previews, off the worker, so each wait covers only the render its frame posted.
 * The wait's bound, shared by every frame of one call, is a hang guard, not a latency budget.
 *
 * Once a wait has failed, later calls in the same case return at once, so a hang costs the case one
 * guard window.
 *
 * @param window Hidden window driving the frames.
 * @param shell Shell under test.
 * @param frames Idle frames to run before the final consuming frame.
 */
void RunIdleFramesToQuiescence(gui::EditorWindow& window, EditorShell& shell, int frames) {
  if (::testing::Test::HasFatalFailure()) {
    return;
  }
  RenderWorker& renderer = EditorShellTestAccess::Coordinator(shell).renderWorker();
  const tests::HangGuard guard;
  for (int frame = 0; frame < frames; ++frame) {
    RunShellFrame(window, shell);
    ASSERT_TRUE(renderer.waitUntilNoRenderInFlightForTesting(guard.deadline()))
        << "idle frame " << frame << " of " << frames
        << " still had a render in flight when the hang guard expired (request still queued: "
        << renderer.hasPendingRenderForTesting() << ")";
  }
  RunShellFrame(window, shell);
}

void RunFramesUntilDisplayedSelectionBounds(gui::EditorWindow& window, EditorShell& shell) {
  for (const tests::HangGuard guard; guard.active();) {
    RunShellFrame(window, shell);
    if (EditorShellTestAccess::DisplayedSelectionBoundsCount(shell) > 0u) {
      return;
    }

    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
}

/// Hold raster results while a live style edit advances the document.
/// @param window Hidden window driving frames.
/// @param shell Shell whose target is already selected.
/// @return Version of the retained raster/geometry pair.
std::uint64_t HoldRasterWhileLiveDocumentAdvances(gui::EditorWindow& window, EditorShell& shell) {
  RunFramesUntilDisplayedSelectionBounds(window, shell);
  EditorShellTestAccess::HoldRenderResultsForPolls(shell, 64);

  const std::uint64_t presentedVersion = EditorShellTestAccess::DisplayedDocVersion(shell);
  EditorShellTestAccess::ApplyReplayAction(shell,
                                           repro::ReproAction{
                                               .kind = repro::ReproAction::Kind::SetActiveTool,
                                               .tool = "pen",
                                           });
  EditorShellTestAccess::ApplyReplayAction(shell,
                                           repro::ReproAction{
                                               .kind = repro::ReproAction::Kind::SetStyleProperty,
                                               .propertyName = "fill",
                                               .propertyValue = "#010203",
                                           });
  (void)EditorShellTestAccess::App(shell).flushFrame();
  RunShellFrame(window, shell);
  return presentedVersion;
}

bool WaitForStyleSourceDecorations(EditorShell& shell) {
  const tests::HangGuard guard;
  do {
    EditorShellTestAccess::UpdateSourceStyleDecorations(shell);
    if (EditorShellTestAccess::StyleSourceDecorationsValid(shell)) {
      return true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  } while (guard.active());

  return false;
}

ImGuiWindow* FindSourceEditorWindow() {
  for (ImGuiWindow* window : ImGui::GetCurrentContext()->Windows) {
    if (std::string_view(window->Name).find("Source/##source") != std::string_view::npos) {
      return window;
    }
  }
  return nullptr;
}

float SourceEditorContentHeight() {
  const ImGuiWindow* window = FindSourceEditorWindow();
  return window != nullptr ? window->DC.CursorMaxPos.y - window->DC.CursorStartPos.y : 0.0f;
}

void DriveGlobalShortcut(EditorShell& shell, const std::vector<ImGuiKey>& keys, bool ctrl = false,
                         bool shift = false, bool super = false, bool textInputActive = false,
                         const std::function<void()>& renderUi = {}) {
  ImGuiIO& io = ImGui::GetIO();
  io.DisplaySize = ImVec2(640.0f, 480.0f);
  io.ConfigMacOSXBehaviors = false;
  if (!io.Fonts->IsBuilt()) {
    io.Fonts->Build();
  }
  if (ctrl) {
    io.AddKeyEvent(ImGuiMod_Ctrl, true);
  }
  if (shift) {
    io.AddKeyEvent(ImGuiMod_Shift, true);
  }
  if (super) {
    io.AddKeyEvent(ImGuiMod_Super, true);
  }
  for (ImGuiKey key : keys) {
    io.AddKeyEvent(key, true);
  }

  ImGui::NewFrame();
  if (renderUi) {
    renderUi();
  }
  if (textInputActive) {
    io.WantTextInput = true;
  }
  EditorShellTestAccess::HandleGlobalShortcuts(shell);
  ImGui::Render();

  for (ImGuiKey key : keys) {
    io.AddKeyEvent(key, false);
  }
  if (super) {
    io.AddKeyEvent(ImGuiMod_Super, false);
  }
  if (shift) {
    io.AddKeyEvent(ImGuiMod_Shift, false);
  }
  if (ctrl) {
    io.AddKeyEvent(ImGuiMod_Ctrl, false);
  }
  ImGui::NewFrame();
  if (renderUi) {
    renderUi();
  }
  ImGui::Render();
}

void RenderToolbarFrame(gui::EditorWindow& window, EditorShell& shell, const ImVec2& cursor,
                        const ImVec2& mouse, bool mouseDown) {
  (void)window;
  ImGuiIO& io = ImGui::GetIO();
  io.DisplaySize = ImVec2(640.0f, 480.0f);
  if (!io.Fonts->IsBuilt()) {
    io.Fonts->Build();
  }
  io.AddMousePosEvent(mouse.x, mouse.y);
  io.AddMouseButtonEvent(0, mouseDown);

  ImGui::NewFrame();
  constexpr ImGuiWindowFlags kHostFlags =
      ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoSavedSettings;
  ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f), ImGuiCond_Always);
  ImGui::SetNextWindowSize(ImVec2(220.0f, 100.0f), ImGuiCond_Always);
  ImGui::Begin("EditorShellToolbarMouseHost", nullptr, kHostFlags);
  ImGui::SetCursorScreenPos(cursor);
  EditorShellTestAccess::RenderFillStrokeToolbarWidget(shell);
  ImGui::End();
  ImGui::Render();
}

bool DrawDataContainsColor(ImU32 color) {
  const ImDrawData* drawData = ImGui::GetDrawData();
  if (drawData == nullptr) {
    return false;
  }
  for (int listIndex = 0; listIndex < drawData->CmdListsCount; ++listIndex) {
    const ImDrawList* drawList = drawData->CmdLists[listIndex];
    for (const ImDrawVert& vertex : drawList->VtxBuffer) {
      if (vertex.col == color) {
        return true;
      }
    }
  }
  return false;
}

void ClickToolbar(gui::EditorWindow& window, EditorShell& shell, const ImVec2& cursor,
                  const ImVec2& mouse) {
  RenderToolbarFrame(window, shell, cursor, mouse, /*mouseDown=*/false);
  RenderToolbarFrame(window, shell, cursor, mouse, /*mouseDown=*/true);
  RenderToolbarFrame(window, shell, cursor, mouse, /*mouseDown=*/false);
}

std::optional<ImVec2> CurrentPopupFirstButtonCenter() {
  ImGuiContext* context = ImGui::GetCurrentContext();
  if (context == nullptr || context->OpenPopupStack.empty() ||
      context->OpenPopupStack.back().Window == nullptr) {
    return std::nullopt;
  }
  const ImGuiWindow* popup = context->OpenPopupStack.back().Window;
  return ImVec2(popup->DC.CursorStartPos.x + 45.0f,
                popup->DC.CursorStartPos.y + ImGui::GetFrameHeight() * 0.5f);
}

void RenderToolPaletteFrame(gui::EditorWindow& window, EditorShell& shell, const ImVec2& paneOrigin,
                            const ImVec2& contentRegion, const ImVec2& mouse, bool mouseDown,
                            const char* capture = nullptr) {
  ImGuiIO& io = ImGui::GetIO();
  io.DisplaySize = ImVec2(640.0f, 480.0f);
  if (!io.Fonts->IsBuilt()) {
    io.Fonts->Build();
  }
  io.AddMousePosEvent(mouse.x, mouse.y);
  io.AddMouseButtonEvent(0, mouseDown);

  window.beginFrame();
  constexpr ImGuiWindowFlags kHostFlags =
      ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoSavedSettings;
  ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f), ImGuiCond_Always);
  ImGui::SetNextWindowSize(ImVec2(640.0f, 480.0f), ImGuiCond_Always);
  ImGui::Begin("EditorShellToolPaletteMouseHost", nullptr, kHostFlags);
  EditorShellTestAccess::RenderToolPalette(shell, paneOrigin, contentRegion);
  ImGui::End();
  if (capture) {
    const auto bitmap = window.endFrameAndReadPixels();
    ASSERT_FALSE(bitmap.empty());
    if (const char* dir = std::getenv("TEST_UNDECLARED_OUTPUTS_DIR")) {
      const auto path = std::filesystem::path(dir) / capture;
      (void)svg::RendererImageIO::writeRgbaPixelsToPngFile(path.string().c_str(), bitmap.pixels,
                                                           bitmap.dimensions.x, bitmap.dimensions.y,
                                                           bitmap.rowBytes / 4u);
    }
  } else {
    window.endFrame();
  }
}

/// Screen center of \p slot's button in the tool palette laid out for \p paneOrigin and
/// \p contentRegion.
ImVec2 ToolbarSlotCenter(EditorShell& shell, const ImVec2& paneOrigin, const ImVec2& contentRegion,
                         ToolbarSlot slot) {
  const Box2d palette =
      EditorShellTestAccess::ToolPaletteScreenRect(shell, paneOrigin, contentRegion);
  const float buttonSize = EditorShellTestAccess::AdaptiveUiLayout(shell).toolButtonSize;
  const float index = static_cast<float>(slot);
  return ImVec2(static_cast<float>(palette.topLeft.x) + 8.0f + index * (buttonSize + 4.0f) +
                    buttonSize * 0.5f,
                static_cast<float>((palette.topLeft.y + palette.bottomRight.y) * 0.5));
}

void RenderPaneMouseFrame(gui::EditorWindow& window, EditorShell& shell,
                          const Vector2d& documentPoint, bool mouseDown,
                          const Vector2d& renderPaneOrigin = Vector2d(20.0, 30.0),
                          const Vector2d& renderPaneSize = Vector2d(400.0, 260.0),
                          bool shift = false, bool option = false, bool command = false,
                          bool doubleClick = false) {
  const Vector2d screenPoint = shell.viewportForReadback().documentToScreen(documentPoint);

  ImGuiIO& io = ImGui::GetIO();
  io.DisplaySize = ImVec2(640.0f, 480.0f);
  io.AddKeyEvent(ImGuiMod_Shift, shift);
  io.AddKeyEvent(ImGuiMod_Alt, option);
  io.AddKeyEvent(ImGuiMod_Ctrl, command);
  io.AddMousePosEvent(static_cast<float>(screenPoint.x), static_cast<float>(screenPoint.y));
  io.AddMouseButtonEvent(0, mouseDown);

  window.beginFrame();
  if (doubleClick) {
    io.MouseClickedCount[0] = 2;
  }
  EditorShellTestAccess::RenderRenderPane(
      shell, renderPaneOrigin, renderPaneSize,
      ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoSavedSettings);
  window.endFrame();

  io.AddKeyEvent(ImGuiMod_Ctrl, false);
  io.AddKeyEvent(ImGuiMod_Alt, false);
  io.AddKeyEvent(ImGuiMod_Shift, false);
}

void RenderContextMenuFrame(gui::EditorWindow& window, EditorShell& shell) {
  ImGuiIO& io = ImGui::GetIO();
  io.DisplaySize = ImVec2(640.0f, 480.0f);
  if (!io.Fonts->IsBuilt()) {
    io.Fonts->Build();
  }

  window.beginFrame();
  ImGui::SetNextWindowPos(ImVec2(20.0f, 20.0f), ImGuiCond_Always);
  ImGui::SetNextWindowSize(ImVec2(220.0f, 120.0f), ImGuiCond_Always);
  ImGui::Begin(
      "EditorShellContextMenuHost", nullptr,
      ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoSavedSettings);
  EditorShellTestAccess::RenderRenderPaneContextMenu(shell);
  ImGui::End();
  window.endFrame();
}

Box2d RenderSourcePaneSplitterFrame(gui::EditorWindow& window, EditorShell& shell,
                                    float sourcePaneWidth, const ImVec2& mouse, bool mouseDown,
                                    float windowWidth = 640.0f) {
  ImGuiIO& io = ImGui::GetIO();
  io.DisplaySize = ImVec2(640.0f, 480.0f);
  io.AddMousePosEvent(mouse.x, mouse.y);
  io.AddMouseButtonEvent(0, mouseDown);

  window.beginFrame();
  EditorShellTestAccess::RenderSourcePaneSplitter(shell, windowWidth, /*paneOriginY=*/0.0f,
                                                  /*paneHeight=*/220.0f, sourcePaneWidth);
  const ImVec2 itemMin = ImGui::GetItemRectMin();
  const ImVec2 itemMax = ImGui::GetItemRectMax();
  window.endFrame();
  return Box2d(Vector2d(itemMin.x, itemMin.y), Vector2d(itemMax.x, itemMax.y));
}

void RenderReferenceHighlightChipFrame(gui::EditorWindow& window, EditorShell& shell,
                                       const ImVec2& mouse, bool mouseDown) {
  ImGuiIO& io = ImGui::GetIO();
  io.DisplaySize = ImVec2(640.0f, 480.0f);
  if (!io.Fonts->IsBuilt()) {
    io.Fonts->Build();
  }
  io.AddMousePosEvent(mouse.x, mouse.y);
  io.AddMouseButtonEvent(0, mouseDown);

  window.beginFrame();
  constexpr ImGuiWindowFlags kHostFlags =
      ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoSavedSettings;
  ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f), ImGuiCond_Always);
  ImGui::SetNextWindowSize(ImVec2(640.0f, 480.0f), ImGuiCond_Always);
  ImGui::Begin("EditorShellReferenceChipHost", nullptr, kHostFlags);
  EditorShellTestAccess::RenderReferenceHighlightChip(shell);
  ImGui::End();
  window.endFrame();
}

struct EditingScopeBreadcrumbItem {
  ImRect rect;
  ImGuiID id;
  ImGuiID expectedLabelId;
  bool hovered;
};

std::optional<EditingScopeBreadcrumbItem> RenderEditingScopeBreadcrumbFrame(
    gui::EditorWindow& window, EditorShell& shell, const char* expectedLabel,
    const ImVec2& mouse = ImVec2(-100.0f, -100.0f), bool mouseDown = false) {
  ImGuiIO& io = ImGui::GetIO();
  io.DisplaySize = ImVec2(640.0f, 480.0f);
  if (!io.Fonts->IsBuilt()) {
    io.Fonts->Build();
  }
  io.AddMousePosEvent(mouse.x, mouse.y);
  io.AddMouseButtonEvent(0, mouseDown);

  window.beginFrame();
  ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f), ImGuiCond_Always);
  ImGui::SetNextWindowSize(ImVec2(640.0f, 480.0f), ImGuiCond_Always);
  ImGui::Begin(
      "EditorShellBreadcrumbHost", nullptr,
      ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoSavedSettings);
  // INVARIANT: Use a zero-ID item to distinguish no scope chip from a submitted button.
  ImGui::Dummy(ImVec2(1.0f, 1.0f));
  EditorShellTestAccess::RenderEditingScopeBreadcrumb(shell);
  std::optional<EditingScopeBreadcrumbItem> item;
  if (ImGui::GetCurrentContext()->LastItemData.ID != 0) {
    item = EditingScopeBreadcrumbItem{ImRect(ImGui::GetItemRectMin(), ImGui::GetItemRectMax()),
                                      ImGui::GetCurrentContext()->LastItemData.ID,
                                      ImGui::GetID(expectedLabel), ImGui::IsItemHovered()};
  }
  ImGui::End();
  window.endFrame();
  return item;
}

void RenderSelectionSizeChipFrame(
    gui::EditorWindow& window, EditorShell& shell,
    const SelectionTransformHandleIntent& hoverTransformIntent,
    const std::optional<SelectTool::ActiveGesturePreview>& activeGesturePreview) {
  ImGuiIO& io = ImGui::GetIO();
  io.DisplaySize = ImVec2(640.0f, 480.0f);
  if (!io.Fonts->IsBuilt()) {
    io.Fonts->Build();
  }

  window.beginFrame();
  constexpr ImGuiWindowFlags kHostFlags =
      ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoSavedSettings;
  ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f), ImGuiCond_Always);
  ImGui::SetNextWindowSize(ImVec2(640.0f, 480.0f), ImGuiCond_Always);
  ImGui::Begin("EditorShellSelectionChipHost", nullptr, kHostFlags);
  EditorShellTestAccess::RenderSelectionSizeChip(shell, hoverTransformIntent, activeGesturePreview);
  ImGui::End();
  window.endFrame();
}

void RunHiddenWindowShellConstructsAndRunsFrames(double contentScale) {
  gui::EditorWindow window = MakeHiddenWindow(contentScale);
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }
  ExpectTestWindowScale(window, Vector2i(640, 480), contentScale);

  {
    EditorShell emptyShell(window, EditorShellOptions{});
    EXPECT_FALSE(emptyShell.valid());
  }

  EditorShellOptions options;
  options.initialSource = std::string(kInitialSvg);
  options.initialPath = "memory.svg";
  options.editorNoticeText = "test notice";
  EditorShell shell(window, std::move(options));

  ASSERT_TRUE(shell.valid());
  EXPECT_FALSE(shell.selectedElementLabelForReadback().has_value());

  window.beginFrame();
  shell.runFrame();
  window.endFrame();

  const EditorAdaptiveUiLayout& adaptiveLayout = EditorShellTestAccess::AdaptiveUiLayout(shell);
  EXPECT_TRUE(adaptiveLayout.compactTouch());
  EXPECT_FLOAT_EQ(adaptiveLayout.topBarHeight, 52.0f);
  EXPECT_FLOAT_EQ(adaptiveLayout.toolButtonSize, 44.0f);
  EXPECT_FALSE(adaptiveLayout.showPaintControls);
  EXPECT_FALSE(adaptiveLayout.showTextFormatBar);
  EXPECT_FALSE(adaptiveLayout.showCanvasScrollbars);

  const LayerInspectorStatusReadback status = shell.layerInspectorStatusForReadback();
  EXPECT_GE(status.viewportDesiredCanvas.x, 0);
  EXPECT_GE(status.viewportDesiredCanvas.y, 0);
  EXPECT_FALSE(shell.selectedElementLabelForReadback().has_value());

  shell.setContentOnlyCaptureForNextFrameForReplay(true);
  shell.overrideViewportForReplay(shell.viewportForReadback());

  window.beginFrame();
  shell.runFrame();
  window.endFrame();

  EXPECT_TRUE(shell.valid());
}

TEST(EditorShellTest, AnimationPreviewWaitsForPresentationAndRestartsWithoutEdits) {
  gui::EditorWindow window = MakeHiddenWindow();
  ASSERT_TRUE(window.valid());
  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  EditorApp& app = EditorShellTestAccess::App(shell);
  const std::string source(app.document().document().source());
  const bool dirty = app.isDirty();
  const bool canUndo = app.canUndo();

  EditorShellTestAccess::SetAnimationPreview(shell, true);
  EXPECT_TRUE(EditorShellTestAccess::IsAnimationPreview(shell));
  EditorShellTestAccess::AdvanceAnimationPreview(shell, 10.0);
  const std::uint64_t initialVersion = app.document().currentFrameVersion();
  EditorShellTestAccess::AdvanceAnimationPreview(shell, 10.008);
  EXPECT_EQ(app.document().currentFrameVersion(), initialVersion);
  EditorShellTestAccess::AdvanceAnimationPreview(shell, 10.017);
  EXPECT_DOUBLE_EQ(app.document().document().currentTime(), 0.0);
  EditorShellTestAccess::AdvanceAnimationPreview(shell, 10.5);
  EXPECT_DOUBLE_EQ(app.document().document().currentTime(), 0.0);

  EditorShellTestAccess::SetAnimationPreview(shell, false);
  EditorShellTestAccess::AdvanceAnimationPreview(shell, 11.0);
  EXPECT_DOUBLE_EQ(app.document().document().currentTime(), 0.0);
  const std::uint64_t stoppedVersion = app.document().currentFrameVersion();
  EditorShellTestAccess::AdvanceAnimationPreview(shell, 20.0);
  EXPECT_EQ(app.document().currentFrameVersion(), stoppedVersion);
  EditorShellTestAccess::SetAnimationPreview(shell, true);
  EditorShellTestAccess::AdvanceAnimationPreview(shell, 20.0);
  EXPECT_DOUBLE_EQ(app.document().document().currentTime(), 0.0);
  EXPECT_EQ(app.document().document().source(), source);
  EXPECT_EQ(app.isDirty(), dirty);
  EXPECT_EQ(app.canUndo(), canUndo);
}

TEST(EditorShellTest, AnimationPreviewEventFrameDoesNotStartAnotherOrdinaryTick) {
  constexpr std::string_view source = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="32" height="16">
      <rect width="8" height="8"><animate attributeName="x" from="0" to="16" dur="2s"/></rect>
    </svg>)svg";
  gui::EditorWindow window = MakeHiddenWindow();
  ASSERT_TRUE(window.valid());
  EditorShell shell(window, OptionsWithSource(source));
  auto& document = EditorShellTestAccess::App(shell).document();
  EditorShellTestAccess::SetAnimationPreview(shell, true);
  const tests::HangGuard guard;
  while (!EditorShellTestAccess::PreviewInputReady(shell) && guard.active()) {
    if (!EditorShellTestAccess::AnimationResetPending(shell)) {
      EditorShellTestAccess::HoldAnimationAtStart(shell);
    }
    RunShellFrame(window, shell);
  }
  ASSERT_TRUE(EditorShellTestAccess::PreviewInputReady(shell));
  ASSERT_DOUBLE_EQ(document.document().currentTime(), 0.0);
  EditorShellTestAccess::SetPreviewStart(shell, 10.0);
  const auto version = document.currentFrameVersion();
  EditorShellTestAccess::AdvanceAnimationPreview(shell, 10.25, EditorFrameKind::Event);
  EXPECT_DOUBLE_EQ(document.document().currentTime(), 0.0);
  EXPECT_EQ(document.currentFrameVersion(), version);
  EditorShellTestAccess::AdvanceAnimationPreview(shell, 10.25, EditorFrameKind::Scheduled);
  EXPECT_DOUBLE_EQ(document.document().currentTime(), 0.25);
  EXPECT_GT(document.currentFrameVersion(), version);

  EditorShellTestAccess::SetAnimationPreview(shell, false);
  EditorShellTestAccess::AdvanceAnimationPreview(shell, 11.0, EditorFrameKind::Event);
  EXPECT_DOUBLE_EQ(document.document().currentTime(), 0.0);
  EXPECT_FALSE(EditorShellTestAccess::AnimationResetPending(shell));
  EXPECT_EQ(document.document().source(), source);
}

namespace {

std::string MakeTwoFrameGifSvg(std::uint16_t delayCentiseconds, std::uint16_t loopCount) {
  constexpr int kSize = 8;
  svg::GifEncoder encoder({.width = kSize, .height = kSize, .loopCount = loopCount});
  const auto fillFrame = [](std::uint8_t r, std::uint8_t g, std::uint8_t b) {
    std::vector<std::uint8_t> pixels(static_cast<std::size_t>(kSize) * kSize * 4u, 255u);
    for (std::size_t i = 0; i < pixels.size(); i += 4u) {
      pixels[i] = r;
      pixels[i + 1u] = g;
      pixels[i + 2u] = b;
    }
    return pixels;
  };
  encoder.addFrame(fillFrame(255u, 0u, 0u), kSize, delayCentiseconds);
  encoder.addFrame(fillFrame(0u, 0u, 255u), kSize, delayCentiseconds);
  const std::vector<std::uint8_t> gif = encoder.finish();
  return "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"8\" height=\"8\">"
         "<image width=\"8\" height=\"8\" href=\"data:image/gif;base64," +
         std::string(EncodeBase64Data(gif)) + "\"/></svg>";
}

double PreviewSteadyClockSeconds() {
  return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

}  // namespace

TEST(EditorShellTest, AnimationPreviewStaticDocumentStaysIdleAfterInitialPresentation) {
  gui::EditorWindow window = MakeHiddenWindow();
  ASSERT_TRUE(window.valid());
  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  EditorShellTestAccess::DropBackgroundFontPreviews(shell);
  auto& document = EditorShellTestAccess::App(shell).document();
  EditorShellTestAccess::SetAnimationPreview(shell, true);
  const tests::HangGuard guard;
  while (!EditorShellTestAccess::PreviewInputReady(shell) && guard.active()) {
    if (!EditorShellTestAccess::AnimationResetPending(shell)) {
      EditorShellTestAccess::HoldAnimationAtStart(shell);
    }
    RunShellFrame(window, shell);
  }
  ASSERT_TRUE(EditorShellTestAccess::PreviewInputReady(shell));
  ASSERT_DOUBLE_EQ(document.document().currentTime(), 0.0);

  EditorShellTestAccess::SetPreviewStart(shell, 10.0);
  const std::uint64_t versionBefore = document.currentFrameVersion();
  EXPECT_THAT(shell.nextIdleWakeSeconds(), testing::Eq(std::nullopt));
  EditorShellTestAccess::AdvanceAnimationPreview(shell, 10.5, EditorFrameKind::Scheduled);
  EXPECT_EQ(document.currentFrameVersion(), versionBefore);
  EXPECT_DOUBLE_EQ(document.document().currentTime(), 0.0);
}

TEST(EditorShellTest, AnimationPreviewRedrawsAnimatedGifOnlyAtReportedFrameBoundaries) {
  gui::EditorWindow window = MakeHiddenWindow();
  ASSERT_TRUE(window.valid());
  // INVARIANT: This GIF's repeat count adds one play after the first, ending on frame 1 at 210 ms.
  const std::string gifSvg = MakeTwoFrameGifSvg(/*delayCentiseconds=*/7, /*loopCount=*/1);
  EditorShell shell(window, OptionsWithSource(gifSvg));
  EditorShellTestAccess::DropBackgroundFontPreviews(shell);
  auto& app = EditorShellTestAccess::App(shell);
  auto& document = app.document();

  EditorShellTestAccess::SetAnimationPreview(shell, true);
  const tests::HangGuard guard;
  while (!EditorShellTestAccess::PreviewInputReady(shell) && guard.active()) {
    if (!EditorShellTestAccess::AnimationResetPending(shell)) {
      EditorShellTestAccess::HoldAnimationAtStart(shell);
    }
    RunShellFrame(window, shell);
  }
  ASSERT_TRUE(EditorShellTestAccess::PreviewInputReady(shell));
  ASSERT_DOUBLE_EQ(document.document().currentTime(), 0.0);

  // INVARIANT: Start in the future to clamp elapsed time to zero despite host scheduling.
  // Use a 70 ms GIF frame so its wake cannot pass on a 60 Hz tick by coincidence.
  EditorShellTestAccess::SetPreviewStart(shell, PreviewSteadyClockSeconds() + 10.0);
  EXPECT_THAT(shell.nextIdleWakeSeconds(), testing::Optional(testing::FloatNear(0.07f, 1e-4f)));

  EditorShellTestAccess::SetPreviewStart(shell, 10.0);
  const std::uint64_t v0 = document.currentFrameVersion();
  EditorShellTestAccess::AdvanceAnimationPreview(shell, 10.02, EditorFrameKind::Scheduled);
  EditorShellTestAccess::AdvanceAnimationPreview(shell, 10.06, EditorFrameKind::Scheduled);
  EXPECT_EQ(document.currentFrameVersion(), v0);
  EXPECT_DOUBLE_EQ(document.document().currentTime(), 0.0);

  EditorShellTestAccess::AdvanceAnimationPreview(shell, 10.07, EditorFrameKind::Scheduled);
  EXPECT_NEAR(document.document().currentTime(), 0.07, 1e-12);
  EXPECT_EQ(document.currentFrameVersion(), v0 + 1u);

  while (!EditorShellTestAccess::PreviewInputReady(shell) && guard.active()) {
    // The test supplies all scheduled ticks. Drain presentation and cursor setup without
    // advancing the GIF by the wall time these tasks take on the host.
    shell.setNextFrameKind(EditorFrameKind::Event);
    RunShellFrame(window, shell);
  }
  ASSERT_TRUE(EditorShellTestAccess::PreviewInputReady(shell));
  EditorShellTestAccess::SetPreviewStart(shell, 10.0);
  EditorShellTestAccess::AdvanceAnimationPreview(shell, 10.21, EditorFrameKind::Scheduled);
  EXPECT_NEAR(document.document().currentTime(), 0.21, 1e-12);
  while (!EditorShellTestAccess::PreviewInputReady(shell) && guard.active()) {
    RunShellFrame(window, shell);
  }
  ASSERT_TRUE(EditorShellTestAccess::PreviewInputReady(shell));
  const std::uint64_t vFinal = document.currentFrameVersion();
  EXPECT_THAT(shell.nextIdleWakeSeconds(), testing::Eq(std::nullopt));
  EditorShellTestAccess::AdvanceAnimationPreview(shell, 10.5, EditorFrameKind::Scheduled);
  EditorShellTestAccess::AdvanceAnimationPreview(shell, 12.0, EditorFrameKind::Scheduled);
  EXPECT_EQ(document.currentFrameVersion(), vFinal);

  EditorShellTestAccess::SetAnimationPreview(shell, false);
  while ((EditorShellTestAccess::AnimationResetPending(shell) ||
          !EditorShellTestAccess::PreviewInputReady(shell)) &&
         guard.active()) {
    RunShellFrame(window, shell);
  }
  EXPECT_DOUBLE_EQ(document.document().currentTime(), 0.0);
  EXPECT_FALSE(app.isDirty());
  EXPECT_FALSE(app.canUndo());
}

TEST(EditorShellTest, AnimationPreviewSchedulesDiscreteContinuousAndClampedLargeWakes) {
  auto settlePreview = [](gui::EditorWindow& window, EditorShell& shell) {
    EditorShellTestAccess::DropBackgroundFontPreviews(shell);
    EditorShellTestAccess::SetAnimationPreview(shell, true);
    const tests::HangGuard guard;
    while (!EditorShellTestAccess::PreviewInputReady(shell) && guard.active()) {
      if (!EditorShellTestAccess::AnimationResetPending(shell)) {
        EditorShellTestAccess::HoldAnimationAtStart(shell);
      }
      RunShellFrame(window, shell);
    }
    ASSERT_TRUE(EditorShellTestAccess::PreviewInputReady(shell));
  };

  {
    gui::EditorWindow window = MakeHiddenWindow();
    ASSERT_TRUE(window.valid());
    constexpr std::string_view kSetSvg =
        R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="32" height="32">
          <rect width="32" height="32" fill="red">
            <set attributeName="fill" to="blue" begin="0.5s" dur="1s"/>
          </rect>
        </svg>)svg";
    EditorShell shell(window, OptionsWithSource(kSetSvg));
    settlePreview(window, shell);
    EditorShellTestAccess::SetPreviewStart(shell, PreviewSteadyClockSeconds() + 10.0);
    EXPECT_THAT(shell.nextIdleWakeSeconds(), testing::Optional(testing::FloatNear(0.5f, 1e-4f)));
  }

  {
    gui::EditorWindow window = MakeHiddenWindow();
    ASSERT_TRUE(window.valid());
    constexpr std::string_view kAnimateSvg =
        R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="32" height="32">
          <rect width="32" height="32" fill="red">
            <animate attributeName="opacity" from="1" to="0" begin="0s" dur="1s"/>
          </rect>
        </svg>)svg";
    EditorShell shell(window, OptionsWithSource(kAnimateSvg));
    settlePreview(window, shell);
    EditorShellTestAccess::SetPreviewStart(shell, PreviewSteadyClockSeconds() + 10.0);
    EXPECT_THAT(shell.nextIdleWakeSeconds(),
                testing::Optional(testing::FloatNear(1.0f / 60.0f, 1e-4f)));
  }

  {
    gui::EditorWindow window = MakeHiddenWindow();
    ASSERT_TRUE(window.valid());
    constexpr std::string_view kHugeBeginSvg =
        R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="32" height="32">
          <rect width="32" height="32" fill="red">
            <set attributeName="fill" to="blue" begin="1e38s" dur="1s"/>
          </rect>
        </svg>)svg";
    EditorShell shell(window, OptionsWithSource(kHugeBeginSvg));
    settlePreview(window, shell);
    EditorShellTestAccess::SetPreviewStart(shell, PreviewSteadyClockSeconds() + 10.0);
    const auto wake = shell.nextIdleWakeSeconds();
    ASSERT_TRUE(wake.has_value());
    EXPECT_TRUE(std::isfinite(*wake));
    EXPECT_FLOAT_EQ(*wake, 3600.0f);
  }
}

TEST(EditorShellTest, AnimationPreviewHeaderRespondsToMouse) {
  gui::EditorWindow window(TestWindowOptions(
      {.title = "Animation header", .initialWidth = 1600, .initialHeight = 900}, 1.0));
  ASSERT_TRUE(window.valid());
  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  RunShellFrame(window, shell);
  RunShellFrame(window, shell);
  const Box2d rect = EditorShellTestAccess::AnimationControlRect(shell);
  ASSERT_GT(rect.width(), 0.0);
  const ImGuiWindow* layers = ImGui::FindWindowByName(kLayersWindowName);
  ASSERT_NE(layers, nullptr);
  EXPECT_LE(rect.bottomRight.y, layers->Pos.y);
  const ImVec2 previewPoint(static_cast<float>(rect.topLeft.x + rect.width() * 0.75),
                            static_cast<float>(rect.topLeft.y + rect.height() * 0.5));
  for (const bool down : {false, true, false}) {
    ImGui::GetIO().AddMousePosEvent(previewPoint.x, previewPoint.y);
    ImGui::GetIO().AddMouseButtonEvent(0, down);
    RunShellFrame(window, shell);
  }
  EXPECT_TRUE(EditorShellTestAccess::IsAnimationPreview(shell));
}

TEST(EditorShellTest, AnimationPreviewPresentsSuccessiveFrames) {
  gui::EditorWindow window = MakeHiddenWindow();
  ASSERT_TRUE(window.valid());
  const EditorSample* sample = FindEditorSample("animation");
  ASSERT_NE(sample, nullptr);
  EditorShell shell(window, OptionsWithSource(sample->source));
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(8);
  while (EditorShellTestAccess::Coordinator(shell).framePresentation() == nullptr &&
         std::chrono::steady_clock::now() < deadline) {
    RunShellFrame(window, shell);
  }
  ASSERT_NE(EditorShellTestAccess::Coordinator(shell).framePresentation(), nullptr);
  const auto initialVersion =
      EditorShellTestAccess::Coordinator(shell).framePresentation()->identity().version;
  EditorShellTestAccess::SetAnimationPreview(shell, true);
  std::set<std::uint64_t> presentedVersions;
  while (presentedVersions.size() < 3 && std::chrono::steady_clock::now() < deadline) {
    RunShellFrame(window, shell);
    const auto frame = EditorShellTestAccess::Coordinator(shell).framePresentation();
    if (frame != nullptr && frame->identity().version > initialVersion) {
      presentedVersions.insert(frame->identity().version);
    }
  }
  EXPECT_THAT(presentedVersions, testing::SizeIs(3));
}

TEST(EditorShellTest, PreviewHoverUsesCapturedTargetsWithoutSelectingOrEditing) {
  constexpr std::string_view source = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
      <rect id="pad" x="10" y="10" width="80" height="80" fill="red">
        <set attributeName="fill" to="blue" begin="mouseover" end="mouseout"/>
      </rect>
    </svg>)svg";
  gui::EditorWindow window = MakeHiddenWindow();
  ASSERT_TRUE(window.valid());
  EditorShell shell(window, OptionsWithSource(source));
  auto& app = EditorShellTestAccess::App(shell);
  const auto target = app.document().document().querySelector("#pad");
  ASSERT_TRUE(target.has_value());
  EditorShellTestAccess::SetAnimationPreview(shell, true);
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(8);
  std::optional<Vector2d> screenPoint;
  while (std::chrono::steady_clock::now() < deadline) {
    RunShellFrame(window, shell);
    if (!EditorShellTestAccess::AnimationResetPending(shell)) {
      EditorShellTestAccess::HoldAnimationAtStart(shell);
    }
    const auto frame = EditorShellTestAccess::Coordinator(shell).framePresentation();
    if (frame) {
      const Vector2d point = frame->viewport().documentToScreen(Vector2d(50, 50));
      if (frame->pointerTargetAt(point).has_value()) {
        screenPoint = point;
        break;
      }
    }
  }
  ASSERT_TRUE(screenPoint.has_value());
  const auto versionBefore = app.document().currentFrameVersion();
  while (EditorShellTestAccess::PreviewHoveredElement(shell) != target &&
         std::chrono::steady_clock::now() < deadline) {
    ImGui::GetIO().AddMousePosEvent(static_cast<float>(screenPoint->x),
                                    static_cast<float>(screenPoint->y));
    RunShellFrame(window, shell);
  }
  EXPECT_EQ(EditorShellTestAccess::PreviewHoveredElement(shell), target);
  EXPECT_GT(app.document().currentFrameVersion(), versionBefore);
  EXPECT_FALSE(app.hasSelection());
  EXPECT_FALSE(app.isDirty());
  EXPECT_FALSE(app.canUndo());
}

TEST(EditorShellTest, QueuedPreviewClickStartsAtCurrentTimeUsingItsCapturedTarget) {
  constexpr std::string_view source = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="120" height="120">
      <circle id="orb" cx="60" cy="45" r="10" pointer-events="none">
        <animate attributeName="r" values="10;30;10" begin="pad.click" dur="0.6s"/>
      </circle>
      <defs>
        <rect id="pad" x="10" y="90" width="40" height="20">
          <animate attributeName="x" from="10" to="70" dur="1s" fill="freeze"/>
        </rect>
      </defs>
      <use id="pad-instance" href="#pad"/>
    </svg>)svg";
  gui::EditorWindow window = MakeHiddenWindow();
  ASSERT_TRUE(window.valid());
  EditorShell shell(window, OptionsWithSource(source));
  auto& app = EditorShellTestAccess::App(shell);
  auto& document = app.document().document();
  EditorShellTestAccess::SetAnimationPreview(shell, true);
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(8);
  while (!EditorShellTestAccess::PreviewInputReady(shell) &&
         std::chrono::steady_clock::now() < deadline) {
    if (!EditorShellTestAccess::AnimationResetPending(shell)) {
      EditorShellTestAccess::HoldAnimationAtStart(shell);
    }
    RunShellFrame(window, shell);
  }
  ASSERT_TRUE(EditorShellTestAccess::PreviewInputReady(shell));
  ASSERT_DOUBLE_EQ(document.currentTime(), 0);
  const auto frame = EditorShellTestAccess::Coordinator(shell).framePresentation();
  const Vector2d point = frame->viewport().documentToScreen(Vector2d(30, 100));
  const auto target = frame->pointerEventTargetAt(point);
  ASSERT_THAT(target, testing::Ne(std::nullopt));
  EXPECT_EQ(target->element, *document.querySelector("#pad-instance"));
  EXPECT_THAT(target->instancePath, testing::ElementsAre(*document.querySelector("#pad")));
  const std::string sourceBefore(document.source());

  EditorShellTestAccess::ClearPreviewPointer(shell);
  EditorShellTestAccess::SetPreviewStart(shell, 10);
  EditorShellTestAccess::ApplyPreviewInputAt(shell, 20);
  EXPECT_DOUBLE_EQ(document.currentTime(), 0) << "Empty input leaves normal ticking in charge";
  EditorShellTestAccess::QueuePreviewClick(shell, target->element, point, target->instancePath);
  EditorShellTestAccess::ApplyPreviewInputAt(shell, std::numeric_limits<double>::quiet_NaN());
  EXPECT_EQ(EditorShellTestAccess::QueuedPreviewEdges(shell), 2u);
  EXPECT_DOUBLE_EQ(document.currentTime(), 0);
  EditorShellTestAccess::SetPreviewResetPending(shell, true);
  EditorShellTestAccess::ApplyPreviewInputAt(shell, 20);
  EXPECT_EQ(EditorShellTestAccess::QueuedPreviewEdges(shell), 2u);
  EXPECT_DOUBLE_EQ(document.currentTime(), 0);
  EditorShellTestAccess::SetPreviewResetPending(shell, false);
  EditorShellTestAccess::ApplyPreviewInputAt(shell, 20);
  EXPECT_DOUBLE_EQ(document.currentTime(), 10);
  EXPECT_EQ(EditorShellTestAccess::QueuedPreviewEdges(shell), 0u);

  svg::Renderer renderer;
  const auto access = document.tryWriteAccess();
  ASSERT_TRUE(access.has_value());
  for (const auto [time, diameter] : {std::pair(10.3, 60.0), std::pair(10.7, 20.0)}) {
    SCOPED_TRACE(time);
    document.setTime(time);
    renderer.draw(document);
    const auto bounds =
        document.querySelector("#orb")->cast<svg::SVGGeometryElement>().worldBounds();
    ASSERT_TRUE(bounds.has_value());
    EXPECT_NEAR(bounds->width(), diameter, 1e-6);
    const auto padBounds =
        document.querySelector("#pad")->cast<svg::SVGGeometryElement>().worldBounds();
    ASSERT_TRUE(padBounds.has_value());
    EXPECT_NEAR(padBounds->topLeft.x, 70, 1e-6) << "The captured target moved before dispatch";
  }
  EXPECT_EQ(document.source(), sourceBefore);
  EXPECT_FALSE(app.hasSelection());
  EXPECT_FALSE(app.isDirty());
  EXPECT_FALSE(app.canUndo());
}

TEST(EditorShellTest, PreviewHoverDoesNotLeaveTheSharedAncestor) {
  constexpr std::string_view source = R"svg(
    <svg id="root" xmlns="http://www.w3.org/2000/svg"><g id="group">
      <rect id="a" width="10" height="10"/><rect id="b" x="20" width="10" height="10"/>
    </g></svg>)svg";
  gui::EditorWindow window = MakeHiddenWindow();
  ASSERT_TRUE(window.valid());
  EditorShell shell(window, OptionsWithSource(source));
  auto& document = EditorShellTestAccess::App(shell).document().document();
  const auto first = document.querySelector("#a");
  const auto second = document.querySelector("#b");
  ASSERT_THAT(first, testing::Ne(std::nullopt));
  ASSERT_THAT(second, testing::Ne(std::nullopt));
  const auto pair = [](svg::EventType type, const char* id) {
    return std::pair(type, RcString(id));
  };
  EXPECT_THAT(EditorShellTestAccess::HoverTransition(shell, first),
              testing::ElementsAre(pair(svg::EventType::MouseOver, "a"),
                                   pair(svg::EventType::MouseEnter, "root"),
                                   pair(svg::EventType::MouseEnter, "group"),
                                   pair(svg::EventType::MouseEnter, "a")));
  EXPECT_THAT(EditorShellTestAccess::HoverTransition(shell, second),
              testing::ElementsAre(
                  pair(svg::EventType::MouseOut, "a"), pair(svg::EventType::MouseLeave, "a"),
                  pair(svg::EventType::MouseOver, "b"), pair(svg::EventType::MouseEnter, "b")));
}

/// Run Preview frames until the presented frame resolves \p documentPoint to a pointer target.
/// @return The screen position of \p documentPoint in that frame, or nullopt on timeout.
std::optional<Vector2d> AwaitPreviewPointerTarget(gui::EditorWindow& window, EditorShell& shell,
                                                  const Vector2d& documentPoint) {
  for (const tests::HangGuard guard; guard.active();) {
    RunShellFrame(window, shell);
    const auto frame = EditorShellTestAccess::Coordinator(shell).framePresentation();
    if (frame) {
      const Vector2d screenPoint = frame->viewport().documentToScreen(documentPoint);
      if (frame->pointerTargetAt(screenPoint).has_value()) {
        return screenPoint;
      }
    }
  }
  return std::nullopt;
}

TEST(EditorShellTest, PreviewPointerOverUseTargetsTheStableUseElementAcrossTicks) {
  constexpr std::string_view source = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
      <defs><rect id="tile" width="80" height="70" fill="red">
        <animate attributeName="fill" values="red;blue" dur="1s" repeatCount="indefinite"/>
      </rect></defs>
      <use id="u" x="10" y="10" href="#tile"/>
      <rect id="entered" y="90" width="10" height="10" visibility="hidden">
        <set attributeName="visibility" to="visible" begin="tile.mouseover"/>
      </rect>
      <rect id="left" x="20" y="90" width="10" height="10" visibility="hidden">
        <set attributeName="visibility" to="visible" begin="u.mouseout"/>
      </rect>
    </svg>)svg";
  gui::EditorWindow window = MakeHiddenWindow();
  ASSERT_TRUE(window.valid());
  EditorShell shell(window, OptionsWithSource(source));
  auto& app = EditorShellTestAccess::App(shell);
  auto& document = app.document().document();
  const auto use = document.querySelector("#u");
  ASSERT_THAT(use, testing::Ne(std::nullopt));
  EditorShellTestAccess::SetAnimationPreview(shell, true);
  const std::optional<Vector2d> point = AwaitPreviewPointerTarget(window, shell, Vector2d(50, 50));
  ASSERT_TRUE(point.has_value());
  for (const tests::HangGuard guard;
       EditorShellTestAccess::PreviewHoveredElement(shell) != use && guard.active();) {
    ImGui::GetIO().AddMousePosEvent(static_cast<float>(point->x), static_cast<float>(point->y));
    RunShellFrame(window, shell);
  }
  ASSERT_EQ(EditorShellTestAccess::PreviewHoveredElement(shell), use);

  // INVARIANT: Rebuilt use-shadow content must resolve to the same event target. Otherwise
  // each tick can deliver a false pointer leave and enter.
  const auto hoveredFrame = EditorShellTestAccess::Coordinator(shell).framePresentation();
  ASSERT_NE(hoveredFrame, nullptr);
  const auto hoveredVersion = hoveredFrame->identity().version;
  std::set<std::uint64_t> versions;
  std::optional<svg::SVGGraphicsElement> enteredFlag;
  std::optional<svg::SVGGraphicsElement> leftFlag;
  for (const tests::HangGuard guard; (versions.size() < 3 || !enteredFlag) && guard.active();) {
    ImGui::GetIO().AddMousePosEvent(static_cast<float>(point->x), static_cast<float>(point->y));
    RunShellFrame(window, shell);
    const auto frame = EditorShellTestAccess::Coordinator(shell).framePresentation();
    if (frame == nullptr || frame->identity().version <= hoveredVersion ||
        !versions.insert(frame->identity().version).second) {
      continue;
    }
    const auto target = frame->pointerTargetAt(*point);
    EXPECT_THAT(target, testing::Optional(*use));
    const auto eventTarget = frame->pointerEventTargetAt(*point);
    ASSERT_THAT(eventTarget, testing::Ne(std::nullopt));
    EXPECT_THAT(EditorShellTestAccess::HoverTransition(shell, target, eventTarget->instancePath),
                testing::IsEmpty());
    enteredFlag = frame->pointerTargetAt(frame->viewport().documentToScreen(Vector2d(5, 95)));
    if (const auto left =
            frame->pointerTargetAt(frame->viewport().documentToScreen(Vector2d(25, 95)))) {
      leftFlag = left;
    }
  }
  EXPECT_THAT(versions, testing::SizeIs(testing::Ge(3u)));
  EXPECT_GT(document.currentTime(), 0.0);
  EXPECT_THAT(enteredFlag, testing::Optional(*document.querySelector("#entered")))
      << "mouseover on the instance starts timing on its referenced element";
  EXPECT_EQ(leftFlag, std::nullopt) << "re-instantiated <use> content dispatched a mouseout";
  EXPECT_FALSE(app.hasSelection());
  EXPECT_FALSE(app.isDirty());
}

TEST(EditorShellTest, LeavingPreviewRestoresAnAnimatedUseToItsAuthoredPosition) {
  constexpr std::string_view source = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
      <defs><rect id="tile" width="20" height="20" fill="blue"/></defs>
      <use id="u" href="#tile" x="10" y="40">
        <set attributeName="x" to="70" begin="click"/>
      </use>
    </svg>)svg";
  const Vector2d authoredPoint(20, 50);
  const Vector2d animatedPoint(80, 50);
  gui::EditorWindow window = MakeHiddenWindow();
  ASSERT_TRUE(window.valid());
  EditorShell shell(window, OptionsWithSource(source));
  auto& app = EditorShellTestAccess::App(shell);
  const auto use = app.document().document().querySelector("#u");
  ASSERT_THAT(use, testing::Ne(std::nullopt));
  const std::string sourceBefore(app.document().document().source());

  EditorShellTestAccess::SetAnimationPreview(shell, true);
  const std::optional<Vector2d> point = AwaitPreviewPointerTarget(window, shell, authoredPoint);
  ASSERT_TRUE(point.has_value());
  for (const bool down : {false, true, false}) {
    ImGui::GetIO().AddMousePosEvent(static_cast<float>(point->x), static_cast<float>(point->y));
    ImGui::GetIO().AddMouseButtonEvent(0, down);
    RunShellFrame(window, shell);
  }
  std::optional<svg::SVGElement> animatedTarget;
  for (const tests::HangGuard guard; animatedTarget != use && guard.active();) {
    RunShellFrame(window, shell);
    if (const auto frame = EditorShellTestAccess::Coordinator(shell).framePresentation()) {
      animatedTarget = frame->pointerTargetAt(frame->viewport().documentToScreen(animatedPoint));
    }
  }
  ASSERT_THAT(animatedTarget, testing::Optional(testing::AllOf(
                                  testing::Property("id", &svg::SVGElement::id, testing::Eq("u")),
                                  testing::Eq(*use))))
      << "clicking the <use> in Preview starts its animation";

  ImGui::GetIO().AddKeyEvent(ImGuiKey_Escape, true);
  RunShellFrame(window, shell);
  ImGui::GetIO().AddKeyEvent(ImGuiKey_Escape, false);
  RunShellFrame(window, shell);
  ASSERT_FALSE(EditorShellTestAccess::IsAnimationPreview(shell));
  for (const tests::HangGuard guard;
       !EditorShellTestAccess::PreviewInputReady(shell) && guard.active();) {
    RunShellFrame(window, shell);
  }
  ASSERT_TRUE(EditorShellTestAccess::PreviewInputReady(shell));

  const auto authoredHit = app.hitTest(authoredPoint);
  ASSERT_THAT(authoredHit, testing::Ne(std::nullopt));
  EXPECT_THAT(authoredHit->id(), testing::Eq("u"));
  EXPECT_THAT(app.hitTest(animatedPoint), testing::Eq(std::nullopt))
      << "the <use> stayed at its Preview position after leaving Preview";
  EXPECT_EQ(app.document().document().source(), sourceBefore);
  EXPECT_FALSE(app.isDirty());
}

TEST(EditorShellTest, PreviewOnGeodeSplashResolvesUseContentToDocumentElements) {
  gui::EditorWindow window = MakeHiddenWindow();
  ASSERT_TRUE(window.valid());
  const EditorSample* splash = FindEditorSample("geode-splash");
  ASSERT_NE(splash, nullptr);
  EditorShell shell(window, OptionsWithSource(splash->source, "geode_splash.svg"));
  EditorShellTestAccess::SetAnimationPreview(shell, true);
  ASSERT_TRUE(AwaitPreviewPointerTarget(window, shell, Vector2d(10, 10)).has_value());
  const auto frame = EditorShellTestAccess::Coordinator(shell).framePresentation();
  ASSERT_NE(frame, nullptr);
  std::set<RcString> hitIds;
  for (double y = 340; y <= 690; y += 10) {
    for (double x = 300; x <= 640; x += 10) {
      const auto target =
          frame->pointerTargetAt(frame->viewport().documentToScreen(Vector2d(x, y)));
      ASSERT_TRUE(target.has_value()) << "the background covers the canvas at " << x << "," << y;
      ASSERT_THAT(target->tryType(), testing::Ne(std::nullopt));
      hitIds.insert(target->id());
    }
  }
  // INVARIANT: Later-painted shapes cover the other use instances at these probe positions.
  EXPECT_THAT(hitIds, testing::Contains(RcString("quartz-face")))
      << "Hits on <use> content resolve to the <use> element";
}

TEST(EditorShellTest, SelectToolDragsAUseInstanceAndUndoRestoresIt) {
  constexpr std::string_view source = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
      <defs><rect id="tile" width="40" height="40" fill="blue"/></defs>
      <use id="u" x="10" y="10" href="#tile"/>
    </svg>)svg";
  gui::EditorWindow window = MakeHiddenWindow();
  ASSERT_TRUE(window.valid());
  EditorShell shell(window, OptionsWithSource(source));
  EditorApp& app = EditorShellTestAccess::App(shell);
  const auto use = app.document().document().querySelector("#u");
  ASSERT_THAT(use, testing::Ne(std::nullopt));
  const auto runFrameWithMouse = [&](const Vector2d& documentPoint, bool mouseDown) {
    const Vector2d screen = shell.viewportForReadback().documentToScreen(documentPoint);
    ImGuiIO& io = ImGui::GetIO();
    io.AddMousePosEvent(static_cast<float>(screen.x), static_cast<float>(screen.y));
    io.AddMouseButtonEvent(0, mouseDown);
    RunShellFrame(window, shell);
  };
  const auto settle = [&] {
    for (const tests::HangGuard guard; guard.active();) {
      runFrameWithMouse(Vector2d(-20, -20), /*mouseDown=*/false);
      if (!EditorShellTestAccess::HasPendingClick(shell) && !app.document().hasPendingMutations() &&
          !app.document().hasUnmirroredSourceDeltas() &&
          !EditorShellTestAccess::RendererBusy(shell) &&
          EditorShellTestAccess::DisplayedDocVersion(shell) ==
              app.document().currentFrameVersion()) {
        return true;
      }
    }
    return false;
  };
  ASSERT_TRUE(settle());

  app.setSelection(*use);
  ASSERT_TRUE(settle());

  RenderWorker& renderer = shell.renderWorkerForReplay();
  renderer.setReplayRenderDelayIgnoresCancellationForTesting(true);
  renderer.setReplayRenderDelayForTesting(std::chrono::milliseconds(1000));
  EditorShellTestAccess::RequestPresentationRefresh(shell);
  EditorShellTestAccess::SetRequestRenderAtEndOfFrame(shell);
  runFrameWithMouse(Vector2d(20, 20), /*mouseDown=*/false);
  ASSERT_TRUE(EditorShellTestAccess::RendererBusy(shell));
  for (const tests::HangGuard guard;
       app.document().document().tryWriteAccess().has_value() && guard.active();) {
    std::this_thread::sleep_for(tests::kPollInterval);
  }
  ASSERT_FALSE(app.document().document().tryWriteAccess().has_value());
  runFrameWithMouse(Vector2d(20, 20), /*mouseDown=*/true);
  runFrameWithMouse(Vector2d(35, 28), /*mouseDown=*/true);
  runFrameWithMouse(Vector2d(35, 28), /*mouseDown=*/false);
  ASSERT_TRUE(EditorShellTestAccess::HasPendingClick(shell))
      << "The release must happen before the worker yields document access";
  renderer.setReplayRenderDelayForTesting(std::chrono::milliseconds(0));
  renderer.setReplayRenderDelayIgnoresCancellationForTesting(false);
  ASSERT_TRUE(settle());

  ASSERT_THAT(app.selectedElement(), testing::Optional(*use));
  EXPECT_EQ(use->cast<svg::SVGGraphicsElement>().transform(), Transform2d::Translate(15.0, 8.0));
  EXPECT_THAT(use->getAttribute("transform"), testing::Ne(std::nullopt));

  ASSERT_TRUE(app.canUndo());
  app.undo();
  ASSERT_TRUE(settle());
  EXPECT_EQ(use->cast<svg::SVGGraphicsElement>().transform(), Transform2d());
  EXPECT_THAT(app.document().document().source(), testing::Eq(source));
}

TEST(EditorShellTest, ReplacingDocumentStopsAnimationPreview) {
  gui::EditorWindow window = MakeHiddenWindow();
  ASSERT_TRUE(window.valid());
  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  EditorShellTestAccess::SetAnimationPreview(shell, true);
  EditorShellTestAccess::AdvanceAnimationPreview(shell, 10.0);
  ASSERT_TRUE(EditorShellTestAccess::App(shell).loadFromString(kInitialSvg));
  EditorShellTestAccess::AdvanceAnimationPreview(shell, 11.0);
  EXPECT_FALSE(EditorShellTestAccess::IsAnimationPreview(shell));
  EXPECT_DOUBLE_EQ(EditorShellTestAccess::App(shell).document().document().currentTime(), 0.0);
}

TEST(EditorShellTest, HiddenWindowShellConstructsAndRunsFrames) {
  RunHiddenWindowShellConstructsAndRunsFrames(kTestContentScale);
}

#ifdef DONNER_EDITOR_WGPU
#ifndef __EMSCRIPTEN__
TEST(EditorShellTest, EmbeddedIconsStayGpuResidentThroughFirstFrame) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "WGPU hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_THAT(shell.valid(), testing::IsTrue());

  const EmbeddedSvgIconCacheStats bootCache = GetEmbeddedSvgIconCacheStats();
  EXPECT_GT(bootCache.entries, 0u);
  EXPECT_GT(bootCache.gpuAtlases, 0u);
  EXPECT_GT(bootCache.gpuBytes, 0u);
  EXPECT_EQ(bootCache.cpuBytes, 0u);
  EXPECT_EQ(EditorShellTestAccess::PeekIconRendererReadbacks(shell).count, 0);
  EXPECT_THAT(EditorShellTestAccess::NativeCursorsValid(shell), testing::IsFalse());
  EXPECT_THAT(EditorShellTestAccess::ApplyNativeSelectCursor(shell), testing::IsFalse())
      << "the first interaction keeps the platform's standard arrow until custom art is ready";

  RunShellFrame(window, shell);
  EXPECT_EQ(EditorShellTestAccess::PeekIconRendererReadbacks(shell).count, 0);

  const tests::HangGuard guard;
  while (!EditorShellTestAccess::NativeCursorFirstPresentationObserved(shell) && guard.active()) {
    RunShellFrame(window, shell);
    EXPECT_EQ(EditorShellTestAccess::PeekIconRendererReadbacks(shell).count, 0);
  }
  ASSERT_THAT(EditorShellTestAccess::NativeCursorFirstPresentationObserved(shell),
              testing::IsTrue());
  ASSERT_THAT(window.lastFullyPresentedDocumentFrame(), testing::Optional(testing::_));
  EXPECT_THAT(EditorShellTestAccess::NativeCursorsValid(shell), testing::IsFalse());

  RunShellFrame(window, shell);
  EXPECT_EQ(EditorShellTestAccess::PeekIconRendererReadbacks(shell).count, 1);
  ASSERT_THAT(EditorShellTestAccess::NativeCursorsValid(shell), testing::IsTrue());
  EXPECT_THAT(EditorShellTestAccess::ApplyNativeSelectCursor(shell), testing::IsTrue());
  const std::optional<EditorCursorVariant> active =
      EditorShellTestAccess::ActiveNativeCursor(shell);
  ASSERT_THAT(active, testing::Optional(testing::_));
  EXPECT_EQ(active->kind, EditorCursor::Select);
  EXPECT_EQ(active->corner, SelectionTransformCorner::TopLeft);
}
#endif

TEST(EditorShellTest, FramesRetireReplacedLayerThumbnailSnapshots) {
  gui::EditorWindow window = MakeHiddenWindow();
  ASSERT_TRUE(window.valid());
  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_TRUE(shell.valid());
  auto& cache = EditorShellTestAccess::ThumbnailTextures(shell);
  constexpr std::uint64_t kProbeKey = std::numeric_limits<std::uint64_t>::max();
  std::weak_ptr<const svg::RendererTextureSnapshot> retired;
  {
    const auto first = EditorShellTestAccess::RenderProbeThumbnail(shell);
    const auto second = EditorShellTestAccess::RenderProbeThumbnail(shell);
    ASSERT_NE(first, nullptr);
    ASSERT_NE(second, nullptr);
    ASSERT_NE(first, second);
    ASSERT_NE(cache.retainThumbnailTextureSnapshot(kProbeKey, first).texture, 0u);
    ASSERT_NE(cache.retainThumbnailTextureSnapshot(kProbeKey, second).texture, 0u);
    retired = first;
  }
  ASSERT_FALSE(retired.expired());
  ASSERT_EQ(cache.presentationResourceStats().pendingRetiredTextures, 1);
  for (int frame = 0; frame < 3; ++frame) {
    RunShellFrame(window, shell);
    EXPECT_FALSE(retired.expired()) << "Keep replaced thumbnails through the safety window";
  }
  RunShellFrame(window, shell);
  EXPECT_TRUE(retired.expired()) << "Normal editor frames must retire old layer thumbnails";
}

TEST(EditorShellTest, FramesRetireReplacedSampleThumbnailSnapshots) {
  gui::EditorWindow window = MakeHiddenWindow();
  ASSERT_THAT(window.valid(), testing::IsTrue());
  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_THAT(shell.valid(), testing::IsTrue());
  auto& cache = EditorShellTestAccess::SampleThumbnailTextures(shell);
  constexpr std::uint64_t kProbeKey = std::numeric_limits<std::uint64_t>::max();
  std::weak_ptr<const svg::RendererTextureSnapshot> retired;
  {
    const auto first = EditorShellTestAccess::RenderProbeThumbnail(shell);
    const auto second = EditorShellTestAccess::RenderProbeThumbnail(shell);
    ASSERT_THAT(first, testing::NotNull());
    ASSERT_THAT(second, testing::NotNull());
    ASSERT_THAT(cache.retainThumbnailTextureSnapshot(kProbeKey, first).contentAccepted,
                testing::IsTrue());
    ASSERT_THAT(cache.retainThumbnailTextureSnapshot(kProbeKey, second).contentAccepted,
                testing::IsTrue());
    retired = first;
  }
  ASSERT_THAT(retired.expired(), testing::IsFalse());
  for (int frame = 0; frame < 3; ++frame) {
    RunShellFrame(window, shell);
    EXPECT_THAT(retired.expired(), testing::IsFalse());
  }
  RunShellFrame(window, shell);
  EXPECT_THAT(retired.expired(), testing::IsTrue());
}

TEST(EditorShellTest, AlphaMaskModeIsPartOfSnapshotRegistrationIdentity) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "WGPU hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_THAT(shell.valid(), testing::IsTrue());
  auto& cache = EditorShellTestAccess::ThumbnailTextures(shell);
  const auto snapshot = EditorShellTestAccess::RenderProbeThumbnail(shell);
  ASSERT_THAT(snapshot, testing::NotNull());
  constexpr std::uint64_t kProbeKey = std::numeric_limits<std::uint64_t>::max() - 1u;
  const auto artwork = cache.retainThumbnailTextureSnapshot(kProbeKey, snapshot,
                                                            /*alphaMask=*/false);
  const auto mask = cache.retainThumbnailTextureSnapshot(kProbeKey, snapshot,
                                                         /*alphaMask=*/true);
  EXPECT_NE(artwork.texture, 0u);
  EXPECT_NE(mask.texture, 0u);
  EXPECT_NE(artwork.texture, mask.texture);
  EXPECT_EQ(cache.presentationResourceStats().pendingRetiredTextures, 1);
}

TEST(EditorShellTest, UiRuntimeProducersUseFramebufferDevice) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "WGPU hidden editor window is unavailable on this host";
  }
  const std::shared_ptr<geode::GeodeDevice> primary = window.geodeDevice();
  const std::shared_ptr<geode::GeodeDevice> framebuffer = window.geodeFramebufferDevice();
  ASSERT_NE(primary, nullptr);
  ASSERT_NE(framebuffer, nullptr);
  const std::uint64_t primaryDeviceId = primary->runtimeDevice().deviceId();
  const std::uint64_t framebufferDeviceId = framebuffer->runtimeDevice().deviceId();
  ASSERT_NE(primaryDeviceId, framebufferDeviceId);

  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_TRUE(shell.valid());
  const std::uint64_t uploadDeviceId =
      EditorShellTestAccess::UploadPresentationBitmapDeviceId(shell);
  EXPECT_THAT(uploadDeviceId, testing::Eq(framebufferDeviceId));
  EXPECT_THAT(uploadDeviceId, testing::Ne(primaryDeviceId));
  EXPECT_THAT(EditorShellTestAccess::RenderLayerThumbnailDeviceId(shell),
              testing::Eq(framebufferDeviceId));
}

TEST(EditorShellTest, CpuAdoptionDoesNotStartPreviewsBeforeForegroundPresentation) {
  gui::EditorWindow window(TestWindowOptions({
      .title = "Blocked first-frame preview admission",
      .initialWidth = 1600,
      .initialHeight = 900,
  }));
  if (!window.valid()) {
    GTEST_SKIP() << "WGPU hidden editor window is unavailable on this host";
  }
  std::uint64_t completedSerial = std::numeric_limits<std::uint64_t>::max();
  window.setPresentationCompletionProbeForTesting([&] { return completedSerial; });

  EditorShellOptions options = OptionsWithSource(
      R"(<svg xmlns="http://www.w3.org/2000/svg" width="640" height="400" viewBox="0 0 640 400"/>)");
  options.showWelcome = true;
  EditorShell shell(window, options);
  ASSERT_TRUE(shell.valid());
  // INVARIANT: Hold the debounce because a HiDPI canvas commit posts a result that these
  // directly driven sidebar frames do not poll, leaving the renderer busy at host-dependent times.
  RenderCoordinatorTestAccess::useFakeSchedulingClock(EditorShellTestAccess::Coordinator(shell));
  for (int frame = 0; frame < 3; ++frame) {
    RunShellFrame(window, shell);
  }
  const auto oldPresentation = window.lastFullyPresentedDocumentFrame();
  ASSERT_TRUE(oldPresentation.has_value());
  completedSerial = 0;
  ASSERT_FALSE(EditorShellTestAccess::AdaptiveUiLayout(shell).compactTouch());
  // INVARIANT: Fill the UI queue before loading so no adopted capture can be admitted even
  // if its worker result arrives immediately.
  for (int frame = 0; frame < 3; ++frame) {
    RunShellFrame(window, shell);
  }
  const std::uint64_t blockedAdmission = window.presentationAdmissionSequence();
  RunShellFrame(window, shell);
  ASSERT_EQ(window.presentationAdmissionSequence(), blockedAdmission)
      << "presentation admission must be blocked before the sample load";

  EditorShellTestAccess::QueueSampleLoad(shell, "basic-shapes");
  EditorShellTestAccess::ConfirmPendingSampleLoadDiscard(shell);
  EditorShellTestAccess::ProcessPendingSampleLoad(shell);
  EditorShellTestAccess::PrepareSingleFontPreviewRequest(shell, "Bebas Neue");
  ASSERT_EQ(EditorShellTestAccess::PendingFontPreviewCount(shell), 1u);
  const std::size_t layerRendersBefore = EditorShellTestAccess::RenderedLayerThumbnailCount(shell);
  const std::size_t previewRequestsBefore =
      EditorShellTestAccess::RequestedAuxiliaryPreviewCount(shell);

  bool adopted = false;
  const auto adoptionDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (std::chrono::steady_clock::now() < adoptionDeadline) {
    shell.prepareFrame();
    RunShellFrame(window, shell);
    if (EditorShellTestAccess::DisplayedDocVersion(shell) ==
        EditorShellTestAccess::App(shell).document().currentFrameVersion()) {
      adopted = true;
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  ASSERT_TRUE(adopted) << "The CPU result did not adopt while presentation admission was blocked";
  ASSERT_EQ(window.presentationAdmissionSequence(), blockedAdmission)
      << "a frame drawing the adopted capture was admitted for presentation";
  ASSERT_FALSE(EditorShellTestAccess::ShowSamplePicker(shell));

  const auto acceptedFrame = EditorShellTestAccess::Coordinator(shell).framePresentation();
  ASSERT_NE(acceptedFrame, nullptr);
  EditorShellTestAccess::InstallFramePresentation(shell, nullptr);
  EXPECT_FALSE(EditorShellTestAccess::ForegroundPresentationAcknowledged(shell));
  EditorShellTestAccess::InstallFramePresentation(shell, acceptedFrame);
  ASSERT_TRUE(tests::WaitForNoRenderInFlight(shell.renderWorkerForReplay()));

  const std::uint64_t blockedWakeSerial = window.wakeEventLoopRequestSerialForTesting();
  for (int frame = 0; frame < 3; ++frame) {
    window.beginFrame();
    EditorShellTestAccess::RenderSidebars(shell);
    EditorShellTestAccess::AdvanceFontPreviewGeneration(shell);
    window.endFrame();
    EXPECT_EQ(window.wakeEventLoopRequestSerialForTesting(), blockedWakeSerial);
  }
  EXPECT_EQ(EditorShellTestAccess::RenderedLayerThumbnailCount(shell), layerRendersBefore);
  EXPECT_EQ(EditorShellTestAccess::RequestedAuxiliaryPreviewCount(shell), previewRequestsBefore);
  EXPECT_EQ(EditorShellTestAccess::PendingFontPreviewCount(shell), 1u);

  // INVARIANT: Fence retirement opens admission. A failed UI pass still cannot acknowledge
  // the adopted capture.
  completedSerial = std::numeric_limits<std::uint64_t>::max();
  window.forceUiPassFailureForTesting(true);
  const std::uint64_t owedWakeSerial = window.presentedDocumentWakeSerialForTesting();
  window.beginFrame();
  window.endFrame();
  EXPECT_EQ(window.presentedDocumentWakeSerialForTesting(), owedWakeSerial);
  EXPECT_FALSE(EditorShellTestAccess::ForegroundPresentationAcknowledged(shell));
  EXPECT_EQ(EditorShellTestAccess::RenderedLayerThumbnailCount(shell), layerRendersBefore);
  EXPECT_EQ(EditorShellTestAccess::RequestedAuxiliaryPreviewCount(shell), previewRequestsBefore);
  EXPECT_EQ(EditorShellTestAccess::PendingFontPreviewCount(shell), 1u);

  window.forceUiPassFailureForTesting(false);
  window.setPresentationFrameIdentity(/*frameId=*/999, oldPresentation->captureId,
                                      oldPresentation->documentGeneration,
                                      oldPresentation->frameVersion,
                                      /*pointerX=*/0.0, /*pointerY=*/0.0,
                                      /*mouseDown=*/false,
                                      /*dragging=*/false,
                                      /*inputRepresented=*/true, /*viewportZoom=*/1.0);
  window.beginFrame();
  window.endFrame();
  EXPECT_FALSE(EditorShellTestAccess::ForegroundPresentationAcknowledged(shell));
  EXPECT_EQ(window.presentedDocumentWakeSerialForTesting(), owedWakeSerial);

  // INVARIANT: Only completion of the matching adopted capture releases preview work.
  // Keep cached previews and pending jobs available throughout the hold.
  EditorShellTestAccess::InstallFramePresentation(shell, acceptedFrame);
  window.beginFrame();
  window.endFrame();
  window.pollIdleGpu();
  EXPECT_EQ(window.presentedDocumentWakeSerialForTesting(), owedWakeSerial + 1u);
  ASSERT_TRUE(EditorShellTestAccess::ForegroundPresentationAcknowledged(shell));
  window.beginFrame();
  window.endFrame();
  EXPECT_EQ(window.presentedDocumentWakeSerialForTesting(), owedWakeSerial + 1u);
  window.beginFrame();
  EditorShellTestAccess::RenderSidebars(shell);
  EditorShellTestAccess::AdvanceFontPreviewGeneration(shell);
  window.endFrame();
  EXPECT_GT(EditorShellTestAccess::RenderedLayerThumbnailCount(shell), layerRendersBefore);
  EXPECT_GT(EditorShellTestAccess::RequestedAuxiliaryPreviewCount(shell), previewRequestsBefore);
}

TEST(EditorShellTest, SettledEmptyDocumentDoesNotBlockFontPreviews) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "WGPU hidden editor window is unavailable on this host";
  }
  EditorShell shell(
      window,
      OptionsWithSource(R"(<svg xmlns="http://www.w3.org/2000/svg" width="0" height="0"/>)"));
  ASSERT_TRUE(shell.valid());
  RenderCoordinator& coordinator = EditorShellTestAccess::Coordinator(shell);
  ASSERT_EQ(coordinator.framePresentation(), nullptr);
  ASSERT_TRUE(EditorShellTestAccess::ForegroundPresentationAcknowledged(shell));

  const std::size_t requestedBefore = EditorShellTestAccess::RequestedAuxiliaryPreviewCount(shell);
  EditorShellTestAccess::RequestFontPreviews(shell, {"Bebas Neue"});
  EditorShellTestAccess::AdvanceFontPreviewGeneration(shell);
  EXPECT_GT(EditorShellTestAccess::RequestedAuxiliaryPreviewCount(shell), requestedBefore);
}

TEST(EditorShellTest, InputFramesLeaveActiveFontPreviewRunning) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "WGPU hidden editor window is unavailable on this host";
  }
  EditorShell shell(
      window,
      OptionsWithSource(R"(<svg xmlns="http://www.w3.org/2000/svg" width="0" height="0"/>)"));
  ASSERT_TRUE(shell.valid());
  EditorShellTestAccess::DropBackgroundFontPreviews(shell);
  RunShellFrame(window, shell);
  auto& worker = EditorShellTestAccess::Coordinator(shell).renderWorker();
  // The delay only holds the preview on the worker across the input frame; nothing asserts on it.
  worker.setSampleThumbnailRenderDelayForTesting(std::chrono::seconds(2));
  EditorShellTestAccess::PrepareSingleFontPreviewRequest(shell, "Bebas Neue");
  EditorShellTestAccess::AdvanceVisiblePreviews(shell);
  const bool started = tests::WaitUntil([&] { return worker.sampleThumbnailRenderStats().active; });
  worker.setSampleThumbnailRenderDelayForTesting(std::chrono::milliseconds(0));
  ASSERT_THAT(started, testing::IsTrue())
      << "stats=" << testing::PrintToString(worker.sampleThumbnailRenderStats());
  const std::uint64_t cancelledBefore = worker.sampleThumbnailRenderStats().cancelled;

  // Only the preview step runs inside the input frame, so no foreground render can preempt the
  // preview and stand in for the guard.
  ImGui::GetIO().AddMousePosEvent(2.0f, 2.0f);
  window.beginFrame();
  ASSERT_THAT(window.inputEventsConsumedThisFrame(), testing::IsTrue());
  EditorShellTestAccess::AdvanceVisiblePreviews(shell);
  window.endFrame();

  const bool finished =
      tests::WaitUntil([&] { return !worker.sampleThumbnailRenderStats().active; });
  ASSERT_THAT(finished, testing::IsTrue());
  EXPECT_THAT(worker.sampleThumbnailRenderStats(),
              testing::Field("cancelled", &SampleThumbnailRenderStats::cancelled, cancelledBefore))
      << "the sample picker's input guard must not reach format-bar font previews";
  FormatBarFontPreview preview;
  for (const tests::HangGuard guard; guard.active() && !preview.available();) {
    EditorShellTestAccess::AdvanceVisiblePreviews(shell);
    preview = EditorShellTestAccess::FontPreviewForFamily(shell, "Bebas Neue");
    if (!preview.available()) {
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
  }
  EXPECT_THAT(preview.available(), testing::IsTrue());
}

TEST(EditorShellTest, SidebarPresentationWakeTracksOnlyRenderableRasterDemand) {
  gui::EditorWindow window(TestWindowOptions({
      .title = "Sidebar presentation wake policy",
      .initialWidth = 844,
      .initialHeight = 390,
  }));
  if (!window.valid()) {
    GTEST_SKIP() << "WGPU hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_TRUE(shell.valid());
  EditorShellTestAccess::SetForegroundPresentationObligation(
      shell, {.documentGeneration = 91, .frameVersion = 7, .captureId = 3});
  EditorShellTestAccess::SetSidebarSnapshotRefreshPending(shell, true);

  const EditorAdaptiveUiLayout compact = ComputeEditorAdaptiveUiLayout({
      .windowWidth = 844.0f,
      .windowHeight = 390.0f,
      .preferTouch = true,
  });
  ASSERT_TRUE(compact.compactTouch());
  EditorShellTestAccess::SetAdaptiveUiLayout(shell, compact);
  EditorShellTestAccess::SetCompactPanelVisible(shell, true);
  window.beginFrame();
  EditorShellTestAccess::RenderSidebars(shell);
  EXPECT_FALSE(window.hasPendingPresentedDocumentWakeForTesting())
      << "compact swatches never consume raster thumbnails and must not arm their wake";
  window.endFrame();

  EditorShellTestAccess::SetAdaptiveUiLayout(shell, ComputeEditorAdaptiveUiLayout({
                                                        .windowWidth = 1600.0f,
                                                        .windowHeight = 900.0f,
                                                        .preferTouch = false,
                                                    }));
  EditorShellTestAccess::SetCompactPanelVisible(shell, false);
  EditorShellTestAccess::SetSidebarSnapshotRefreshPending(shell, false);
  window.beginFrame();
  EditorShellTestAccess::RenderSidebars(shell);
  EXPECT_TRUE(window.hasPendingPresentedDocumentWakeForTesting())
      << "a non-sample first load with stale rows must arm one wake without font demand";
  window.endFrame();
}

TEST(EditorShellTest, NewShellInvalidatesPriorProducerPresentationAck) {
  gui::EditorWindow window(TestWindowOptions({
      .title = "Reused-window presentation producer",
      .initialWidth = 1600,
      .initialHeight = 900,
  }));
  if (!window.valid()) {
    GTEST_SKIP() << "WGPU hidden editor window is unavailable on this host";
  }
  std::uint64_t completedSerial = std::numeric_limits<std::uint64_t>::max();
  window.setPresentationCompletionProbeForTesting([&] { return completedSerial; });

  gui::EditorWindow::PresentedDocumentFrameIdentity firstIdentity;
  std::uint64_t previousProducerSerial = 0;
  // INVARIANT: Freeze the debounce so a slow host cannot replace the capture identity while
  // the comparison runs. A HiDPI commit would create a different capture.
  {
    EditorShell first(window, OptionsWithSource(kInitialSvg));
    ASSERT_TRUE(first.valid());
    RenderCoordinatorTestAccess::useFakeSchedulingClock(EditorShellTestAccess::Coordinator(first));
    bool acknowledged = false;
    for (int attempt = 0; attempt < 200; ++attempt) {
      first.prepareFrame();
      RunShellFrame(window, first);
      const auto frame = EditorShellTestAccess::Coordinator(first).framePresentation();
      const auto presented = window.lastFullyPresentedDocumentFrame();
      if (frame != nullptr && frame->identity().captureId > 0 && presented.has_value() &&
          *presented == gui::EditorWindow::PresentedDocumentFrameIdentity{
                            .documentGeneration = frame->identity().documentGeneration,
                            .frameVersion = frame->identity().version,
                            .captureId = frame->identity().captureId}) {
        firstIdentity = *presented;
        acknowledged = true;
        break;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    ASSERT_TRUE(acknowledged);
    ASSERT_GT(firstIdentity.captureId, 0u);

    completedSerial = 0;
    for (int frame = 0; frame < 3; ++frame) {
      RunShellFrame(window, first);
    }
    ASSERT_EQ(window.lastFullyPresentedDocumentFrame(), firstIdentity);
    previousProducerSerial = window.geodeFramebufferDevice()->runtimeDevice().lastSubmittedSerial();
  }

  EditorShell second(window, OptionsWithSource(kInitialSvg));
  ASSERT_TRUE(second.valid());
  RenderCoordinatorTestAccess::useFakeSchedulingClock(EditorShellTestAccess::Coordinator(second));
  EXPECT_FALSE(window.lastFullyPresentedDocumentFrame().has_value());
  const std::size_t layerRendersBefore = EditorShellTestAccess::RenderedLayerThumbnailCount(second);

  bool adopted = false;
  for (int attempt = 0; attempt < 200; ++attempt) {
    second.prepareFrame();
    RunShellFrame(window, second);
    if (EditorShellTestAccess::DisplayedDocVersion(second) ==
            EditorShellTestAccess::App(second).document().currentFrameVersion() &&
        EditorShellTestAccess::Coordinator(second).framePresentation() != nullptr) {
      adopted = true;
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  ASSERT_TRUE(adopted);
  const auto secondIdentity = EditorShellTestAccess::ForegroundPresentationObligation(second);
  ASSERT_TRUE(secondIdentity.has_value());
  ASSERT_EQ(*secondIdentity, firstIdentity);
  EXPECT_EQ(EditorShellTestAccess::RenderedLayerThumbnailCount(second), layerRendersBefore);
  ASSERT_TRUE(tests::WaitForNoRenderInFlight(second.renderWorkerForReplay()));

  EditorShellTestAccess::PrepareSingleFontPreviewRequest(second, "Bebas Neue");
  ASSERT_EQ(EditorShellTestAccess::PendingFontPreviewCount(second), 1u);
  const std::size_t previewRequestsBefore =
      EditorShellTestAccess::RequestedAuxiliaryPreviewCount(second);

  window.beginFrame();
  EditorShellTestAccess::AdvanceFontPreviewGeneration(second);
  EditorShellTestAccess::RenderSidebars(second);
  window.endFrame();
  EXPECT_FALSE(EditorShellTestAccess::ForegroundPresentationAcknowledged(second));
  EXPECT_EQ(EditorShellTestAccess::RenderedLayerThumbnailCount(second), layerRendersBefore);
  EXPECT_EQ(EditorShellTestAccess::RequestedAuxiliaryPreviewCount(second), previewRequestsBefore);
  EXPECT_EQ(EditorShellTestAccess::PendingFontPreviewCount(second), 1u);

  completedSerial = previousProducerSerial;
  window.pollIdleGpu();
  EXPECT_THAT(EditorShellTestAccess::ForegroundPresentationAcknowledged(second), testing::IsFalse())
      << "old producer completions cannot acknowledge a reused document/capture token";
  window.beginFrame();
  window.endFrame();
  EXPECT_THAT(EditorShellTestAccess::ForegroundPresentationAcknowledged(second), testing::IsFalse())
      << "the new producer's accepted frame is still waiting for GPU completion";
  completedSerial = std::numeric_limits<std::uint64_t>::max();
  window.pollIdleGpu();
  EXPECT_THAT(EditorShellTestAccess::ForegroundPresentationAcknowledged(second), testing::IsTrue());
}
#endif

/// Drives one shell whose only artwork is `#target`, a magenta rectangle, and compares the
/// presented document area with the same document before the rectangle was ever visible, or with
/// that page and the rectangle drawn at its place.
class EditorShellEmptyFrameTest : public testing::Test {
protected:
  static constexpr std::string_view kNoRendering = R"(display="none")";
  static constexpr std::string_view kVisible = R"(class="shown")";

  void open(std::string_view source) {
    window_.emplace(TestWindowOptions({.title = "Empty frame",
                                       .initialWidth = 800,
                                       .initialHeight = 600,
                                       .forceOffscreenRenderTarget = true,
                                       .enableFramebufferReadback = true}));
    if (!window_->valid()) {
      GTEST_SKIP() << "Framebuffer readback is unavailable on this host";
    }
    shell_ = std::make_unique<EditorShell>(*window_, OptionsWithSource(source));
    ASSERT_TRUE(shell_->valid());
    RenderCoordinatorTestAccess::useFakeSchedulingClock(coordinator());
    // INVARIANT: Only the document may use the render worker, so every counted render is its own.
    EditorShellTestAccess::DropBackgroundFontPreviews(*shell_);
    EditorShellTestAccess::SetSourcePaneVisible(*shell_, true);
    settle();
  }

  /// Opens the document without visible artwork, records it, then shows the rectangle.
  /// @param targetBody Ends the rectangle's start tag, which may get more attributes.
  /// @param beforeTarget Goes before the rectangle, such as the start tag of a group.
  /// @param opacity Opacity that these attributes and groups give the rectangle.
  void openThenShow(std::string_view targetBody = "/>", std::string_view beforeTarget = "",
                    double opacity = 1.0) {
    open(std::format(R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="120" height="80">
  <clipPath id="away"><rect x="100" y="60" width="10" height="10"/></clipPath>
  <filter id="shift"><feOffset dx="0" dy="0"/></filter>
  {}<rect id="target" x="10" y="12" width="40" height="24" fill="#ff00ff" {}{}
</svg>
)svg",
                     beforeTarget, kNoRendering, targetBody));
    if (IsSkipped() || HasFatalFailure()) {
      return;
    }
    // The source edits below may outline the rectangle, so only its inside has a known color.
    const Box2d inside = Box2d::FromXYWH(14.0, 16.0, 32.0, 16.0);
    blankFrame_ = CaptureShellFrame(*window_, *shell_);
    blank_ = crop(blankFrame_, canvas_);
    ASSERT_FALSE(blank_.empty());
    replaceSource(kNoRendering, kVisible);
    settle();
    const svg::RendererBitmap shownFrame = CaptureShellFrame(*window_, *shell_);
    shown_ = crop(shownFrame, canvas_);
    tests::CompareBitmapToBitmap(crop(shownFrame, inside),
                                 paintedWithTarget(crop(blankFrame_, inside), opacity),
                                 "rectangle_is_shown", tests::PixelmatchIdentityParams());
  }

  RenderCoordinator& coordinator() { return EditorShellTestAccess::Coordinator(*shell_); }
  EditorApp& app() { return EditorShellTestAccess::App(*shell_); }

  void settle() {
    RunIdleFramesToQuiescence(*window_, *shell_, 5);
    RenderCoordinatorTestAccess::makeCanvasCommitDue(coordinator());
    RenderCoordinatorTestAccess::makeRasterViewportSettled(coordinator());
    RunIdleFramesToQuiescence(*window_, *shell_, 5);
  }

  /// Replaces text through the source pane, as typing does, and waits for the document to change.
  void replaceSource(std::string_view from, std::string_view to) {
    SCOPED_TRACE(from);
    TextEditor& source = EditorShellTestAccess::Source(*shell_);
    source.resetTextChanged();
    const std::size_t begin = source.getText().find(from);
    ASSERT_NE(begin, std::string::npos);
    source.setSelection(source.getCoordinatesAtByteOffset(begin),
                        source.getCoordinatesAtByteOffset(begin + from.size()));
    const std::uint64_t versionBefore = app().document().currentFrameVersion();
    source.insertText(to);
    for (const tests::HangGuard guard;
         guard.active() && app().document().currentFrameVersion() == versionBefore;) {
      RunShellFrame(*window_, *shell_);
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    ASSERT_NE(app().document().currentFrameVersion(), versionBefore);
  }

  /// Cuts a document area out of a captured frame, at the current view.
  svg::RendererBitmap crop(const svg::RendererBitmap& framebuffer, const Box2d& documentRect) {
    return CropDocumentRect(framebuffer, shell_->viewportForReadback(), window_->displayScale(),
                            documentRect);
  }

  /// Captures the next frame's document area.
  svg::RendererBitmap documentPixels() {
    return crop(CaptureShellFrame(*window_, *shell_), canvas_);
  }

  /// Returns the opaque picture \p page after the rectangle's color was painted over all of it.
  static svg::RendererBitmap paintedWithTarget(svg::RendererBitmap page, double opacity) {
    constexpr std::array<double, 4> kMagenta = {255.0, 0.0, 255.0, 255.0};
    for (std::size_t i = 0; i < page.pixels.size(); ++i) {
      page.pixels[i] = static_cast<std::uint8_t>(
          std::lround(std::lerp(static_cast<double>(page.pixels[i]), kMagenta[i % 4], opacity)));
    }
    return page;
  }

  void expectCurrentVersionPresented() {
    EXPECT_EQ(EditorShellTestAccess::DisplayedDocVersion(*shell_),
              app().document().currentFrameVersion());
  }

  /// The presented frame is final: no result counted as a failure, and no later render follows.
  void expectNoRetries() {
    EXPECT_EQ(coordinator().nothingToPresentResultTotalForDiagnostics(), 0u);
    EXPECT_THAT(coordinator().nextNothingToPresentRetryWakeSeconds(), testing::Eq(std::nullopt));
    int posted = 0;
    const auto countPosts = [&] {
      for (int frame = 0; frame < 3; ++frame) {
        RunIdleFramesToQuiescence(*window_, *shell_, 0);
        posted += EditorShellTestAccess::RenderRequestsPosted(*shell_);
      }
    };
    for (const std::chrono::milliseconds delay : NothingToPresentRetry::kRetryDelays) {
      RenderCoordinatorTestAccess::advanceFakeSchedulingClock(delay);
      countPosts();
    }
    EXPECT_EQ(posted, 0) << "a settled document must not be rendered again";
  }

  std::optional<gui::EditorWindow> window_;
  std::unique_ptr<EditorShell> shell_;
  const Box2d canvas_ = Box2d::FromXYWH(0.0, 0.0, 120.0, 80.0);
  svg::RendererBitmap blankFrame_;  //!< Whole frame without artwork.
  svg::RendererBitmap blank_;       //!< Document area without artwork: the page background alone.
  svg::RendererBitmap shown_;       //!< Document area with the rectangle.
};

/// A source edit that hides the rectangle. The views always refer to string literals.
struct HidingEdit {
  std::string_view name;
  std::string_view from;
  std::string_view to;

  friend std::ostream& operator<<(std::ostream& os, const HidingEdit& edit) {
    return os << edit.name;
  }
};

class EditorShellHidingEditTest : public EditorShellEmptyFrameTest,
                                  public testing::WithParamInterface<HidingEdit> {};

TEST_P(EditorShellHidingEditTest, ClearsTheOldFrameAndRestoresIt) {
  openThenShow();
  if (IsSkipped() || HasFatalFailure()) {
    return;
  }
  ASSERT_NO_FATAL_FAILURE(replaceSource(GetParam().from, GetParam().to));
  settle();
  tests::CompareBitmapToBitmap(documentPixels(), blank_, "hidden",
                               tests::PixelmatchIdentityParams());
  expectCurrentVersionPresented();
  expectNoRetries();

  ASSERT_NO_FATAL_FAILURE(replaceSource(GetParam().to, GetParam().from));
  settle();
  tests::CompareBitmapToBitmap(documentPixels(), shown_, "restored",
                               tests::PixelmatchIdentityParams());
  expectCurrentVersionPresented();
}

constexpr std::string_view kShownTarget =
    R"(<rect id="target" x="10" y="12" width="40" height="24" fill="#ff00ff" class="shown"/>)";

constexpr HidingEdit kHidingEdits[] = {
    {"MoveLeft", R"(x="10" y="12")", R"(x="-500" y="12")"},
    {"MoveRight", R"(x="10" y="12")", R"(x="5000" y="12")"},
    {"MoveUp", R"(x="10" y="12")", R"(x="10" y="-500")"},
    {"MoveDown", R"(x="10" y="12")", R"(x="10" y="5000")"},
    {"DisplayNone", R"(class="shown")", R"(display="none")"},
    {"Opacity", R"(class="shown")", R"(opacity="0")"},
    {"Visibility", R"(class="shown")", R"(visibility="hidden")"},
    {"ClippedAway", R"(class="shown")", R"attr(clip-path="url(#away)")attr"},
    {"DeleteLastElement", kShownTarget, "<!-- -->"},
    {"ZeroSizeViewBox", R"(height="80">)", R"(height="80" viewBox="0 0 0 0">)"},
};

INSTANTIATE_TEST_SUITE_P(Edits, EditorShellHidingEditTest, testing::ValuesIn(kHidingEdits),
                         [](const testing::TestParamInfo<HidingEdit>& testInfo) {
                           return std::string(testInfo.param.name);
                         });

TEST_F(EditorShellEmptyFrameTest, DocumentWithoutElementsPresentsItsPage) {
  open("<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"120\" height=\"80\">\n</svg>\n");
  if (IsSkipped() || HasFatalFailure()) {
    return;
  }
  ASSERT_NE(coordinator().framePresentation(), nullptr);
  const svg::RendererBitmap empty = documentPixels();
  expectNoRetries();

  ASSERT_NO_FATAL_FAILURE(replaceSource(
      "\n</svg>", "\n<rect width=\"120\" height=\"80\" fill=\"red\" display=\"none\"/></svg>"));
  settle();
  tests::CompareBitmapToBitmap(documentPixels(), empty, "undisplayed_element",
                               tests::PixelmatchIdentityParams());
  expectCurrentVersionPresented();
}

/// Ordinary artwork outside the canvas. Drawn before a layer, it leaves the compositor without any
/// tile to draw once the layer is outside too. The root element alone would get a transparent tile.
constexpr std::string_view kArtworkOutside = R"(<rect x="-900" width="10" height="10"/>)";

/// How the rectangle is painted: alone, or in a compositor layer of its own. The views always refer
/// to string literals.
struct TargetLayer {
  std::string_view name;
  std::string_view targetBody = "/>";
  std::string_view beforeTarget = "";
  double opacity = 1.0;

  friend std::ostream& operator<<(std::ostream& os, const TargetLayer& layer) {
    return os << layer.name;
  }
};

class EditorShellLayeredEmptyFrameTest : public EditorShellEmptyFrameTest,
                                         public testing::WithParamInterface<TargetLayer> {
protected:
  void openThenShowLayer() {
    openThenShow(GetParam().targetBody, GetParam().beforeTarget, GetParam().opacity);
  }
};

// With opacity 0.6 the exact blend of two 8-bit colors is never halfway between two values, so its
// rounding is certain.
constexpr TargetLayer kTargetLayers[] = {
    {"NoLayer"},
    {"Opacity", R"(opacity="0.6"/>)", kArtworkOutside, 0.6},
    {"Filter", R"attr(filter="url(#shift)"/>)attr", kArtworkOutside},
    {"IsolatedGroup", "/></g>",
     R"(<rect x="-900" width="10" height="10"/><g style="isolation: isolate">)"},
    // The layer is the only drawn content.
    {"OnlyAnOpacityGroup", "/></g>", R"(<g opacity="0.6">)", 0.6},
};

INSTANTIATE_TEST_SUITE_P(Layers, EditorShellLayeredEmptyFrameTest, testing::ValuesIn(kTargetLayers),
                         [](const testing::TestParamInfo<TargetLayer>& testInfo) {
                           return std::string(testInfo.param.name);
                         });

TEST_P(EditorShellLayeredEmptyFrameTest, MoveOffTheCanvasClearsTheOldFrame) {
  openThenShowLayer();
  if (IsSkipped() || HasFatalFailure()) {
    return;
  }
  ASSERT_NO_FATAL_FAILURE(replaceSource(R"(x="10" y="12")", R"(x="5000" y="12")"));
  settle();
  tests::CompareBitmapToBitmap(documentPixels(), blank_, "moved_away",
                               tests::PixelmatchIdentityParams());
  expectCurrentVersionPresented();
  expectNoRetries();

  ASSERT_NO_FATAL_FAILURE(replaceSource(R"(x="5000" y="12")", R"(x="10" y="12")"));
  settle();
  tests::CompareBitmapToBitmap(documentPixels(), shown_, "moved_back",
                               tests::PixelmatchIdentityParams());
  expectCurrentVersionPresented();
}

TEST_F(EditorShellEmptyFrameTest, DeletingTheLastChildOfASelectedGroupClearsTheOldFrame) {
  openThenShow("/></g>", std::format(R"({}<g id="group">)", kArtworkOutside));
  if (IsSkipped() || HasFatalFailure()) {
    return;
  }
  app().setSelection(app().document().document().querySelector("#group").value());
  settle();
  ASSERT_NO_FATAL_FAILURE(replaceSource(kShownTarget, "<!-- -->"));
  settle();
  tests::CompareBitmapToBitmap(documentPixels(), blank_, "group_without_children",
                               tests::PixelmatchIdentityParams());
  expectCurrentVersionPresented();
  expectNoRetries();
}

TEST_P(EditorShellLayeredEmptyFrameTest, ZoomedViewWithoutArtworkPresentsItsPage) {
  openThenShowLayer();
  if (IsSkipped() || HasFatalFailure()) {
    return;
  }
  ViewportState view = shell_->viewportForReadback();
  view.zoom = 30.0;
  view.panDocPoint = Vector2d(90.0, 60.0);
  view.panScreenPoint = view.paneOrigin + view.paneSize * 0.5;
  shell_->overrideViewportForReplay(view);
  settle();
  ASSERT_TRUE(shell_->viewportForReadback().rasterViewport().viewportBounded);
  const auto visiblePixels = [&] {
    return crop(CaptureShellFrame(*window_, *shell_), Box2d::FromXYWH(89.0, 59.0, 2.0, 2.0));
  };
  const svg::RendererBitmap page = visiblePixels();
  ASSERT_FALSE(page.empty());
  expectNoRetries();

  ASSERT_NO_FATAL_FAILURE(replaceSource(R"(x="10" y="12")", R"(x="70" y="50")"));
  settle();
  tests::CompareBitmapToBitmap(visiblePixels(), paintedWithTarget(page, GetParam().opacity),
                               "artwork_entered_the_view", tests::PixelmatchIdentityParams());

  ASSERT_NO_FATAL_FAILURE(replaceSource(R"(x="70" y="50")", R"(x="10" y="12")"));
  settle();
  tests::CompareBitmapToBitmap(visiblePixels(), page, "artwork_left_the_view",
                               tests::PixelmatchIdentityParams());
  expectNoRetries();
}

TEST_F(EditorShellEmptyFrameTest, FailedRenderKeepsTheOldFrameAndRetries) {
  openThenShow();
  if (IsSkipped() || HasFatalFailure()) {
    return;
  }
  RenderWorker& worker = coordinator().renderWorker();
  worker.setWithholdCompositorTilesForTesting(true);
  ASSERT_NO_FATAL_FAILURE(replaceSource(R"(x="10" y="12")", R"(x="5000" y="12")"));
  settle();
  tests::CompareBitmapToBitmap(documentPixels(), shown_, "failed_render_keeps_frame",
                               tests::PixelmatchIdentityParams());
  const std::uint64_t failures = coordinator().nothingToPresentResultTotalForDiagnostics();
  EXPECT_GE(failures, 1u);
  EXPECT_THAT(coordinator().nextNothingToPresentRetryWakeSeconds(), testing::Optional(testing::_));

  worker.setWithholdCompositorTilesForTesting(false);
  RenderCoordinatorTestAccess::advanceFakeSchedulingClock(NothingToPresentRetry::kRetryDelays[0]);
  RunIdleFramesToQuiescence(*window_, *shell_, 3);
  EXPECT_EQ(coordinator().nothingToPresentResultTotalForDiagnostics(), failures);
  tests::CompareBitmapToBitmap(documentPixels(), blank_, "retry_presents_empty_frame",
                               tests::PixelmatchIdentityParams());
  expectCurrentVersionPresented();

  worker.setWithholdCompositorTilesForTesting(true);
  ASSERT_NO_FATAL_FAILURE(replaceSource(R"(x="5000" y="12")", R"(x="10" y="12")"));
  settle();
  EXPECT_GT(coordinator().nothingToPresentResultTotalForDiagnostics(), failures);
  EXPECT_THAT(coordinator().nextNothingToPresentRetryWakeSeconds(), testing::Optional(testing::_));
  worker.setWithholdCompositorTilesForTesting(false);
  RenderCoordinatorTestAccess::advanceFakeSchedulingClock(NothingToPresentRetry::kRetryDelays[0]);
  RunIdleFramesToQuiescence(*window_, *shell_, 3);
  tests::CompareBitmapToBitmap(documentPixels(), shown_, "retry_presents_artwork",
                               tests::PixelmatchIdentityParams());
  expectCurrentVersionPresented();
}

TEST_F(EditorShellEmptyFrameTest, DragOffTheCanvasAndBackFollowsThePointer) {
  openThenShow();
  if (IsSkipped() || HasFatalFailure()) {
    return;
  }
  const ViewportState viewport = shell_->viewportForReadback();
  const auto pointerFrame = [&](const Vector2d& documentPoint, bool down) {
    gui::EditorWindowInputOverride input{.mousePosition = viewport.documentToScreen(documentPoint)};
    input.mouseDown[0] = down;
    ExpectPresentationSlot(*window_);
    window_->beginFrameWithInput(input);
    shell_->runFrame();
    window_->endFrame();
    const tests::HangGuard guard;
    ASSERT_TRUE(coordinator().renderWorker().waitUntilNoRenderInFlightForTesting(guard.deadline()));
  };
  const auto dragTo = [&](const Vector2d& documentPoint) {
    for (int frame = 0; frame < 4; ++frame) {
      ASSERT_NO_FATAL_FAILURE(pointerFrame(documentPoint, true));
    }
  };
  // INVARIANT: The selection outline and the size chip are drawn over the document while dragging,
  // so held poses compare a strip inside the rectangle's top edge that neither covers.
  const auto rectangleStrip = [&](const svg::RendererBitmap& framebuffer) {
    return CropDocumentRect(framebuffer, viewport, window_->displayScale(),
                            Box2d::FromXYWH(14.0, 13.0, 20.0, 2.0));
  };
  const auto heldCapture = [&](const Vector2d& documentPoint) {
    gui::EditorWindowInputOverride input{.mousePosition = viewport.documentToScreen(documentPoint)};
    input.mouseDown[0] = true;
    ExpectPresentationSlot(*window_);
    window_->beginFrameWithInput(input);
    shell_->runFrame();
    return window_->endFrameAndReadPixels();
  };
  const svg::RendererBitmap shownStrip = rectangleStrip(CaptureShellFrame(*window_, *shell_));

  constexpr Vector2d kGrab(40.0, 24.0);
  constexpr Vector2d kAway(40.0, 124.0);
  ASSERT_NO_FATAL_FAILURE(pointerFrame(kGrab, false));
  ASSERT_NO_FATAL_FAILURE(pointerFrame(kGrab, true));
  ASSERT_NO_FATAL_FAILURE(dragTo(Vector2d(40.0, 60.0)));
  ASSERT_TRUE(EditorShellTestAccess::SelectToolIsDragging(*shell_));
  ASSERT_NO_FATAL_FAILURE(dragTo(kAway));
  tests::CompareBitmapToBitmap(rectangleStrip(heldCapture(kAway)), rectangleStrip(blankFrame_),
                               "held_off_canvas", tests::PixelmatchIdentityParams());
  ASSERT_NO_FATAL_FAILURE(dragTo(kGrab));
  tests::CompareBitmapToBitmap(rectangleStrip(heldCapture(kGrab)), shownStrip, "held_on_canvas",
                               tests::PixelmatchIdentityParams());
  ASSERT_NO_FATAL_FAILURE(dragTo(kAway));
  ASSERT_NO_FATAL_FAILURE(pointerFrame(kAway, false));
  settle();
  tests::CompareBitmapToBitmap(documentPixels(), blank_, "released_off_canvas",
                               tests::PixelmatchIdentityParams());
  expectCurrentVersionPresented();

  app().clearSelection();
  settle();
  tests::CompareBitmapToBitmap(documentPixels(), blank_, "deselected_off_canvas",
                               tests::PixelmatchIdentityParams());
  expectCurrentVersionPresented();
  expectNoRetries();
}

TEST_F(EditorShellEmptyFrameTest, AnimationThatLeavesAndReturnsPresentsEachPose) {
  openThenShow(
      R"(><animate attributeName="x" values="10;5000;10" dur="3s" calcMode="discrete"/></rect>)");
  if (IsSkipped() || HasFatalFailure()) {
    return;
  }
  EditorShellTestAccess::SetAnimationPreview(*shell_, true);
  settle();
  const auto seek = [&](double seconds) {
    EditorShellTestAccess::SeekPausedPreview(*shell_, seconds);
    for (const tests::HangGuard guard;
         guard.active() && app().document().document().currentTime() != seconds;) {
      RunIdleFramesToQuiescence(*window_, *shell_, 0);
    }
    ASSERT_DOUBLE_EQ(app().document().document().currentTime(), seconds);
    settle();
  };
  ASSERT_NO_FATAL_FAILURE(seek(0.5));
  tests::CompareBitmapToBitmap(documentPixels(), shown_, "animated_on_canvas",
                               tests::PixelmatchIdentityParams());
  ASSERT_NO_FATAL_FAILURE(seek(1.5));
  tests::CompareBitmapToBitmap(documentPixels(), blank_, "animated_away",
                               tests::PixelmatchIdentityParams());
  expectCurrentVersionPresented();
  ASSERT_NO_FATAL_FAILURE(seek(2.5));
  tests::CompareBitmapToBitmap(documentPixels(), shown_, "animated_back",
                               tests::PixelmatchIdentityParams());
  expectCurrentVersionPresented();
  EXPECT_EQ(coordinator().nothingToPresentResultTotalForDiagnostics(), 0u);
}

TEST(EditorShellTest, NothingToPresentRetriesPostFromIdleFrames) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }
  ExpectTestWindowScale(window, Vector2i(640, 480), kTestContentScale);
  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_TRUE(shell.valid());
  RenderCoordinator& coordinator = EditorShellTestAccess::Coordinator(shell);
  RenderCoordinatorTestAccess::useFakeSchedulingClock(coordinator);
  coordinator.renderWorker().setWithholdCompositorTilesForTesting(true);
  // INVARIANT: Remove startup font jobs so unrelated previews cannot consume the worker
  // between this test's posted renders.
  EditorShellTestAccess::DropBackgroundFontPreviews(shell);
  const std::size_t previewRequestsBefore =
      EditorShellTestAccess::RequestedAuxiliaryPreviewCount(shell);

  const auto runIdleFrames = [&](int frames) {
    RunIdleFramesToQuiescence(window, shell, frames);
    return coordinator.nothingToPresentResultTotalForDiagnostics();
  };

  std::ignore = runIdleFrames(30);
  RenderCoordinatorTestAccess::makeCanvasCommitDue(coordinator);
  RenderCoordinatorTestAccess::makeRasterViewportSettled(coordinator);
  const std::uint64_t settled = runIdleFrames(10);
  const std::uint64_t retryVersion =
      EditorShellTestAccess::App(shell).document().currentFrameVersion();
  const Vector2i retryCanvas = EditorShellTestAccess::App(shell).document().document().canvasSize();
  ASSERT_GE(settled, 1u) << "the editor's first render must have produced nothing to present";
  EXPECT_EQ(runIdleFrames(10), settled) << "no retry before its delay has passed";

  std::uint64_t expected = settled;
  for (const std::chrono::milliseconds delay : NothingToPresentRetry::kRetryDelays) {
    RenderCoordinatorTestAccess::advanceFakeSchedulingClock(delay);
    ++expected;
    EXPECT_EQ(runIdleFrames(10), expected)
        << "the retry due after " << delay.count() << " ms must post from an idle frame; "
        << RenderCoordinatorTestAccess::overviewScheduleState(
               coordinator, EditorShellTestAccess::App(shell), shell.viewportForReadback());
    EXPECT_THAT(EditorShellTestAccess::App(shell).document().currentFrameVersion(),
                testing::Eq(retryVersion));
    EXPECT_THAT(EditorShellTestAccess::App(shell).document().document().canvasSize(),
                testing::Eq(retryCanvas));
  }
  RenderCoordinatorTestAccess::advanceFakeSchedulingClock(std::chrono::minutes(1));
  EXPECT_EQ(runIdleFrames(10), expected) << "after the last retry, idle frames post nothing";
  EXPECT_EQ(coordinator.nextNothingToPresentRetryWakeSeconds(), std::nullopt);
  EXPECT_EQ(EditorShellTestAccess::RequestedAuxiliaryPreviewCount(shell), previewRequestsBefore)
      << "no preview work may share the render worker with the retries";
}

TEST(EditorShellTest, DueNothingToPresentRetryWaitsForTheSamplePickerWithoutWaking) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_TRUE(shell.valid());
  RenderCoordinator& coordinator = EditorShellTestAccess::Coordinator(shell);
  RenderCoordinatorTestAccess::useFakeSchedulingClock(coordinator);
  coordinator.renderWorker().setWithholdCompositorTilesForTesting(true);
  EditorShellTestAccess::DropBackgroundFontPreviews(shell);
  const auto runIdleFrames = [&](int frames) {
    RunIdleFramesToQuiescence(window, shell, frames);
    return coordinator.nothingToPresentResultTotalForDiagnostics();
  };
  const std::uint64_t settled = runIdleFrames(30);
  ASSERT_GE(settled, 1u);

  EditorShellTestAccess::SetShowSamplePicker(shell, true);
  RenderCoordinatorTestAccess::advanceFakeSchedulingClock(
      NothingToPresentRetry::kRetryDelays.front());
  EXPECT_EQ(runIdleFrames(10), settled) << "the picker covers the canvas, so nothing renders";
  EXPECT_EQ(coordinator.nextNothingToPresentRetryWakeSeconds(), std::nullopt)
      << "a due retry that cannot post must not keep the idle loop awake";

  EditorShellTestAccess::SetShowSamplePicker(shell, false);
  EXPECT_EQ(runIdleFrames(10), settled + 1) << "the due retry posts once the picker closes";
}

void RunFullFrameSmokeCoversPanelSourceAndContextMenuStates(double contentScale) {
  gui::EditorWindow window = MakeHiddenWindow(contentScale);
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }
  ExpectTestWindowScale(window, Vector2i(640, 480), contentScale);

  EditorShell shell(window, OptionsWithSource(kReferencedSvg, "referenced.svg"));
  ASSERT_TRUE(shell.valid());
  EditorShellTestAccess::ConfigureViewport(shell, Box2d::FromXYWH(0.0, 0.0, 120.0, 80.0));

  auto target = EditorShellTestAccess::App(shell).document().document().querySelector("#target");
  ASSERT_TRUE(target.has_value());
  EditorShellTestAccess::App(shell).setSelection(*target);
  RunFramesUntilDisplayedSelectionBounds(window, shell);

  // INVARIANT: Exercise DockSpace with a full frame so its layout rebuild includes the debugger
  // node.
  EditorShellTestAccess::SetShowCompositorDebugPanel(shell, true);
  window.beginFrame();
  shell.runFrame();
  window.endFrame();
  EXPECT_TRUE(shell.valid());

  EditorShellTestAccess::SetDockLayoutLocked(shell, false);
  window.beginFrame();
  shell.runFrame();
  window.endFrame();
  EXPECT_FALSE(EditorShellTestAccess::DockLayoutLocked(shell));

  EditorShellTestAccess::RequestDockLayoutReset(shell);
  window.beginFrame();
  shell.runFrame();
  window.endFrame();
  EXPECT_FALSE(EditorShellTestAccess::DockLayoutResetRequested(shell));

  EditorShellTestAccess::SetSourcePaneVisible(shell, false);
  window.beginFrame();
  shell.runFrame();
  window.endFrame();
  EXPECT_FALSE(EditorShellTestAccess::SourcePaneVisible(shell));

  EditorShellTestAccess::SetSourcePaneVisible(shell, true);
  EditorShellTestAccess::SetSourceFocusMode(shell, true);
  EditorShellTestAccess::UpdateSourceFocusView(shell, /*scrollToSelection=*/true);
  window.beginFrame();
  shell.runFrame();
  window.endFrame();
  EXPECT_TRUE(EditorShellTestAccess::SourceFocusMode(shell));

  EditorShellTestAccess::OpenRenderPaneContextMenu(shell, Vector2d(12.0, 14.0));
  window.beginFrame();
  shell.runFrame();
  window.endFrame();
  EXPECT_FALSE(EditorShellTestAccess::RenderContextMenuOpenRequested(shell));
}

TEST(EditorShellTest, FullFrameSmokeCoversPanelSourceAndContextMenuStates) {
  RunFullFrameSmokeCoversPanelSourceAndContextMenuStates(kTestContentScale);
}

TEST(EditorShellTest, IntrinsicSizeDocumentInitializesViewportWithoutViewBox) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kIntrinsicSizeSvg, "intrinsic.svg"));
  ASSERT_TRUE(shell.valid());

  window.beginFrame();
  EditorShellTestAccess::RenderRenderPane(
      shell, Vector2d(0.0, 0.0), Vector2d(320.0, 200.0),
      ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoSavedSettings);
  window.endFrame();

  const ViewportState viewport = shell.viewportForReadback();
  EXPECT_GT(viewport.documentViewBox.width(), 100.0);
  EXPECT_GT(viewport.documentViewBox.height(), 50.0);
}

TEST(EditorShellTest, SelectionReadbackAndIdleWakeReflectSourceState) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_TRUE(shell.valid());
  EXPECT_FALSE(shell.nextIdleWakeSeconds().has_value());
  EXPECT_FALSE(shell.selectedElementLabelForReadback().has_value());

  auto target = EditorShellTestAccess::App(shell).document().document().querySelector("#target");
  ASSERT_TRUE(target.has_value());
  EditorShellTestAccess::App(shell).setSelection(*target);

  EXPECT_EQ(shell.selectedElementLabelForReadback(), "<rect> #target");
  EXPECT_TRUE(EditorShellTestAccess::HighlightSelectionSourceIfNeeded(shell));
  ASSERT_FALSE(EditorShellTestAccess::Source(shell).getSelectedText().empty());

  const std::vector<SourceByteRange> ranges =
      EditorShellTestAccess::SourceHoverRangesForElements(shell, {*target});
  ASSERT_FALSE(ranges.empty());
  EditorShellTestAccess::RevealSourceRange(shell, ranges.front());

  const std::optional<float> idleWake = shell.nextIdleWakeSeconds();
  ASSERT_TRUE(idleWake.has_value());
  EXPECT_GE(*idleWake, 0.0f);
}

TEST(EditorShellTest, LayerInspectorReadbackIncludesSelectedStyleAndPathDiagnostics) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  constexpr std::string_view kDiagnosticSvg = R"svg(
<svg xmlns="http://www.w3.org/2000/svg" width="120" height="80" viewBox="0 0 120 80">
  <path id="target" d="M 10 12 L 50 12 L 50 36 Z" style="fill: #010203; stroke: #040506"/>
</svg>
)svg";
  EditorShell shell(window, OptionsWithSource(kDiagnosticSvg, "diagnostics.svg"));
  ASSERT_TRUE(shell.valid());
  RenderCoordinator& coordinator = EditorShellTestAccess::Coordinator(shell);
  auto target = EditorShellTestAccess::App(shell).document().document().querySelector("#target");
  ASSERT_TRUE(target.has_value());
  EditorShellTestAccess::App(shell).setSelection(*target);
  (void)target->getComputedStyle();
  RunFramesUntilDisplayedSelectionBounds(window, shell);
  const tests::HangGuard initialRenderGuard;
  ASSERT_TRUE(coordinator.renderWorker().waitUntilNoRenderInFlightForTesting(
      initialRenderGuard.deadline()));
  RunShellFrame(window, shell);
  EXPECT_EQ(coordinator.documentCanvasCommitTotal(), 0u);
  EXPECT_EQ(EditorShellTestAccess::App(shell).document().document().canvasSize(),
            Vector2i(120, 80));
  const tests::HangGuard rebuildGuard;
  ASSERT_THAT(
      coordinator.renderWorker().waitUntilNoRenderInFlightForTesting(rebuildGuard.deadline()),
      testing::IsTrue());
  RunShellFrame(window, shell);

  const LayerInspectorStatusReadback status = shell.layerInspectorStatusForReadback();

  ASSERT_TRUE(status.selectedStyleAttribute.has_value());
  EXPECT_NE(status.selectedStyleAttribute->find("fill: #010203"), std::string::npos);
  ASSERT_TRUE(status.selectedLocalStyleFill.has_value());
  EXPECT_FALSE(status.selectedLocalStyleFill->empty());
  ASSERT_TRUE(status.selectedComputedFill.has_value());
  EXPECT_FALSE(status.selectedComputedFill->empty());
  ASSERT_TRUE(status.selectedRenderingInstanceFill.has_value());
  EXPECT_FALSE(status.selectedRenderingInstanceFill->empty());
  ASSERT_TRUE(status.selectedPathDataAttribute.has_value());
  EXPECT_EQ(*status.selectedPathDataAttribute, "M 10 12 L 50 12 L 50 36 Z");

  // INVARIANT: A canvas commit drops the rendering instance before the replacement render.
  EditorShellTestAccess::App(shell).document().document().setCanvasSize(480, 320);
  const LayerInspectorStatusReadback afterCommit = shell.layerInspectorStatusForReadback();
  EXPECT_THAT(afterCommit.selectedRenderingInstanceFill, testing::Eq(std::nullopt));
  EXPECT_THAT(afterCommit.selectedStyleAttribute,
              testing::Optional(testing::Eq("fill: #010203; stroke: #040506")));
  EXPECT_THAT(afterCommit.selectedLocalStyleFill,
              testing::Optional(testing::Eq("PaintServer(solid rgba(1, 2, 3, 255))")));
  EXPECT_THAT(afterCommit.selectedComputedFill,
              testing::Optional(testing::Eq("PaintServer(solid rgba(1, 2, 3, 255))")));
  EXPECT_THAT(afterCommit.selectedPathDataAttribute,
              testing::Optional(testing::Eq("M 10 12 L 50 12 L 50 36 Z")));
}

TEST(EditorShellTest, ReplayActionsSwitchToolsAndIgnoreUnknownToolNames) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_TRUE(shell.valid());
  EXPECT_TRUE(EditorShellTestAccess::ActiveToolIsSelect(shell));

  EditorShellTestAccess::ApplyReplayAction(shell,
                                           repro::ReproAction{
                                               .kind = repro::ReproAction::Kind::SetActiveTool,
                                               .tool = "pen",
                                           });
  EXPECT_TRUE(EditorShellTestAccess::ActiveToolIsPen(shell));

  EditorShellTestAccess::ApplyReplayAction(shell,
                                           repro::ReproAction{
                                               .kind = repro::ReproAction::Kind::SetActiveTool,
                                               .tool = "text",
                                           });
  EXPECT_TRUE(EditorShellTestAccess::ActiveToolIsText(shell));

  EditorShellTestAccess::ApplyReplayAction(shell,
                                           repro::ReproAction{
                                               .kind = repro::ReproAction::Kind::SetActiveTool,
                                               .tool = "select",
                                           });
  EXPECT_TRUE(EditorShellTestAccess::ActiveToolIsSelect(shell));

  EditorShellTestAccess::ApplyReplayAction(shell,
                                           repro::ReproAction{
                                               .kind = repro::ReproAction::Kind::SetActiveTool,
                                               .tool = "unsupported",
                                           });
  EXPECT_TRUE(EditorShellTestAccess::ActiveToolIsSelect(shell));

  EditorShellTestAccess::ApplyReplayAction(shell,
                                           repro::ReproAction{
                                               .kind = repro::ReproAction::Kind::CommitPenPath,
                                           });
  EXPECT_TRUE(EditorShellTestAccess::ActiveToolIsSelect(shell));
}

TEST(EditorShellTest, ChromeRetainsRasterRevisionWhileLiveDocumentAdvances) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_TRUE(shell.valid());
  EditorApp& app = EditorShellTestAccess::App(shell);
  auto target = app.document().document().querySelector("#target");
  ASSERT_TRUE(target.has_value());
  app.setSelection(*target);

  const std::uint64_t presentedVersion = HoldRasterWhileLiveDocumentAdvances(window, shell);
  ASSERT_GT(presentedVersion, 0u) << "The gate only engages once a render has been presented.";
  ASSERT_TRUE(EditorShellTestAccess::ImmediateChromePlanProduced(shell));
  ASSERT_EQ(EditorShellTestAccess::ImmediateOverlayDocumentVersion(shell),
            std::optional<std::uint64_t>(presentedVersion));
  ASSERT_GT(app.document().currentFrameVersion(), presentedVersion);

  // INVARIANT: Leaving Pen removes the live-geometry allowance. Without a drag projection,
  // frame-version gating must suppress chrome until matching pixels exist.
  EditorShellTestAccess::ApplyReplayAction(shell,
                                           repro::ReproAction{
                                               .kind = repro::ReproAction::Kind::SetActiveTool,
                                               .tool = "select",
                                           });
  RunShellFrame(window, shell);

  ASSERT_EQ(EditorShellTestAccess::DisplayedDocVersion(shell), presentedVersion)
      << "Withheld results should have kept the presented version pinned across the frame.";
  EXPECT_EQ(EditorShellTestAccess::ImmediateOverlayDocumentVersion(shell), presentedVersion);
  EXPECT_TRUE(EditorShellTestAccess::ImmediateChromePlanProduced(shell))
      << "A suppressed overlay refresh must not take the chrome pass with it: without a plan the "
         "frame presents document pixels with no chrome drawn over them, and the selection "
         "outline, bounds and handles blink out until the worker catches up.";
  EXPECT_EQ(EditorShellTestAccess::SelectionChromePathCount(shell), 1u)
      << "The retained chrome should still outline the selected element.";
}

TEST(EditorShellTest, DeselectionDropsChromeWhileRetainingRaster) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_TRUE(shell.valid());
  EditorApp& app = EditorShellTestAccess::App(shell);
  auto target = app.document().document().querySelector("#target");
  ASSERT_TRUE(target.has_value());
  app.setSelection(*target);

  const std::uint64_t presentedVersion = HoldRasterWhileLiveDocumentAdvances(window, shell);
  ASSERT_GT(presentedVersion, 0u);
  ASSERT_EQ(EditorShellTestAccess::SelectionChromePathCount(shell), 1u);

  // INVARIANT: Retained geometry may trail live state, but deselection must clear stale chrome.
  EditorShellTestAccess::ApplyReplayAction(shell,
                                           repro::ReproAction{
                                               .kind = repro::ReproAction::Kind::SetActiveTool,
                                               .tool = "select",
                                           });
  app.clearSelection();
  ASSERT_GT(app.document().currentFrameVersion(), presentedVersion)
      << "The Pen frame must leave the chrome captured ahead of the presented pixels.";
  RunShellFrame(window, shell);

  ASSERT_EQ(EditorShellTestAccess::DisplayedDocVersion(shell), presentedVersion);
  EXPECT_EQ(EditorShellTestAccess::SelectionChromePathCount(shell), 0u)
      << "Chrome captured for the old selection must not survive the deselect just because the "
         "overlay refresh is otherwise suppressed.";
}

TEST(EditorShellTest, ReplayActionSelectCommitsDraftPenPath) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_TRUE(shell.valid());

  EditorShellTestAccess::ApplyReplayAction(shell,
                                           repro::ReproAction{
                                               .kind = repro::ReproAction::Kind::SetActiveTool,
                                               .tool = "pen",
                                           });
  ASSERT_TRUE(EditorShellTestAccess::ActiveToolIsPen(shell));

  shell.queueDocumentSpaceReplayInputForTesting(EditorShellDocumentReplayInput{
      .documentPoint = Vector2d(5.0, 6.0),
      .leftMouseDown = true,
      .leftMousePressed = true,
  });
  EditorShellTestAccess::ApplyPendingDocumentSpaceReplayInput(shell);
  shell.queueDocumentSpaceReplayInputForTesting(EditorShellDocumentReplayInput{
      .documentPoint = Vector2d(5.0, 6.0),
      .leftMouseReleased = true,
  });
  EditorShellTestAccess::ApplyPendingDocumentSpaceReplayInput(shell);

  shell.queueDocumentSpaceReplayInputForTesting(EditorShellDocumentReplayInput{
      .documentPoint = Vector2d(25.0, 16.0),
      .leftMouseDown = true,
      .leftMousePressed = true,
  });
  EditorShellTestAccess::ApplyPendingDocumentSpaceReplayInput(shell);
  shell.queueDocumentSpaceReplayInputForTesting(EditorShellDocumentReplayInput{
      .documentPoint = Vector2d(25.0, 16.0),
      .leftMouseReleased = true,
  });
  EditorShellTestAccess::ApplyPendingDocumentSpaceReplayInput(shell);
  ASSERT_TRUE(EditorShellTestAccess::PenToolIsDrafting(shell));

  EditorShellTestAccess::ApplyReplayAction(shell,
                                           repro::ReproAction{
                                               .kind = repro::ReproAction::Kind::SetActiveTool,
                                               .tool = "select",
                                           });

  EXPECT_TRUE(EditorShellTestAccess::ActiveToolIsSelect(shell));
  EXPECT_FALSE(EditorShellTestAccess::PenToolIsDrafting(shell));
  EXPECT_NE(EditorShellTestAccess::App(shell).document().document().source().find("<path"),
            std::string_view::npos);
}

TEST(EditorShellTest, PenEscapeAfterToolSwitchDiscardsSingleAnchorDraft) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_TRUE(shell.valid());

  DriveGlobalShortcut(shell, {ImGuiKey_P});
  ASSERT_TRUE(EditorShellTestAccess::ActiveToolIsPen(shell));

  shell.queueDocumentSpaceReplayInputForTesting(EditorShellDocumentReplayInput{
      .documentPoint = Vector2d(5.0, 6.0),
      .leftMouseDown = true,
      .leftMousePressed = true,
  });
  EditorShellTestAccess::ApplyPendingDocumentSpaceReplayInput(shell);
  shell.queueDocumentSpaceReplayInputForTesting(EditorShellDocumentReplayInput{
      .documentPoint = Vector2d(5.0, 6.0),
      .leftMouseReleased = true,
  });
  EditorShellTestAccess::ApplyPendingDocumentSpaceReplayInput(shell);
  ASSERT_TRUE(EditorShellTestAccess::PenToolIsDrafting(shell));
  ASSERT_NE(EditorShellTestAccess::App(shell).document().document().source().find("<path"),
            std::string_view::npos);

  DriveGlobalShortcut(shell, {ImGuiKey_V});
  ASSERT_TRUE(EditorShellTestAccess::ActiveToolIsSelect(shell));
  DriveGlobalShortcut(shell, {ImGuiKey_Escape});

  EXPECT_FALSE(EditorShellTestAccess::PenToolIsDrafting(shell));
  EXPECT_EQ(EditorShellTestAccess::App(shell).document().document().source().find("<path"),
            std::string_view::npos);
}

TEST(EditorShellTest, SwitchingAwayFromPenDiscardsSingleAnchorDraft) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_TRUE(shell.valid());

  DriveGlobalShortcut(shell, {ImGuiKey_P});
  ASSERT_TRUE(EditorShellTestAccess::ActiveToolIsPen(shell));
  shell.queueDocumentSpaceReplayInputForTesting(EditorShellDocumentReplayInput{
      .documentPoint = Vector2d(5.0, 6.0),
      .leftMouseDown = true,
      .leftMousePressed = true,
  });
  EditorShellTestAccess::ApplyPendingDocumentSpaceReplayInput(shell);
  shell.queueDocumentSpaceReplayInputForTesting(EditorShellDocumentReplayInput{
      .documentPoint = Vector2d(5.0, 6.0),
      .leftMouseReleased = true,
  });
  EditorShellTestAccess::ApplyPendingDocumentSpaceReplayInput(shell);
  ASSERT_TRUE(EditorShellTestAccess::PenToolIsDrafting(shell));

  DriveGlobalShortcut(shell, {ImGuiKey_V});

  EXPECT_TRUE(EditorShellTestAccess::ActiveToolIsSelect(shell));
  EXPECT_FALSE(EditorShellTestAccess::PenToolIsDrafting(shell));
  EXPECT_EQ(EditorShellTestAccess::App(shell).document().document().source().find("<path"),
            std::string_view::npos);
}

TEST(EditorShellTest, OptionSuppressesEveryToolShortcut) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_TRUE(shell.valid());
  ASSERT_TRUE(EditorShellTestAccess::ActiveToolIsSelect(shell));

  for (ImGuiKey key : {ImGuiKey_P, ImGuiKey_T, ImGuiKey_I}) {
    SCOPED_TRACE(ImGui::GetKeyName(key));
    DriveGlobalShortcut(shell, {ImGuiMod_Alt, key});
    EXPECT_TRUE(EditorShellTestAccess::ActiveToolIsSelect(shell));
  }

  DriveGlobalShortcut(shell, {ImGuiKey_P});
  EXPECT_TRUE(EditorShellTestAccess::ActiveToolIsPen(shell));
  DriveGlobalShortcut(shell, {ImGuiKey_T});
  EXPECT_TRUE(EditorShellTestAccess::ActiveToolIsText(shell));
  DriveGlobalShortcut(shell, {ImGuiKey_I});
  EXPECT_TRUE(EditorShellTestAccess::ActiveToolIsEyedropper(shell));
}

TEST(EditorShellTest, PenAndTypeShortcutsClearTheBoneDraft) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_TRUE(shell.valid());

  for (ImGuiKey key : {ImGuiKey_P, ImGuiKey_T}) {
    SCOPED_TRACE(ImGui::GetKeyName(key));
    DriveGlobalShortcut(shell, {ImGuiKey_B});
    ASSERT_TRUE(EditorShellTestAccess::ActiveToolIsBone(shell));
    EditorShellTestAccess::SeedBoneRigDraft(shell);
    ASSERT_TRUE(EditorShellTestAccess::HasBoneRigDraft(shell));

    DriveGlobalShortcut(shell, {key});

    EXPECT_FALSE(EditorShellTestAccess::ActiveToolIsBone(shell));
    EXPECT_FALSE(EditorShellTestAccess::HasBoneRigDraft(shell));
  }
}

TEST(EditorShellTest, CursorSetAppliesToolTableCursorsByIdentity) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_TRUE(shell.valid());
  RotateCursorSet& cursorSet = EditorShellTestAccess::CursorSet(shell);
#if defined(DONNER_EDITOR_WGPU) && !defined(__EMSCRIPTEN__)
  const tests::HangGuard guard;
  while (!cursorSet.valid() && guard.active()) {
    RunShellFrame(window, shell);
  }
#endif
  ASSERT_TRUE(cursorSet.valid());

  for (EditorCursor cursor : kEditorCursors) {
    SCOPED_TRACE(static_cast<int>(cursor));
    cursorSet.clearIfActive();
    const bool tableCursor = cursor == EditorCursor::Select ||
                             cursor == EditorCursor::DirectSelect || cursor == EditorCursor::Text ||
                             cursor == EditorCursor::Crosshair;
    EXPECT_EQ(cursorSet.setCursor(cursor), tableCursor);
    if (tableCursor) {
      ASSERT_TRUE(cursorSet.activeCursor().has_value());
      EXPECT_EQ(cursorSet.activeCursor()->kind, cursor);
    } else {
      EXPECT_FALSE(cursorSet.activeCursor().has_value());
    }
  }
  cursorSet.clearIfActive();

  for (const ToolDescriptor& descriptor : kToolDescriptors) {
    if (descriptor.defaultCursor.has_value()) {
      SCOPED_TRACE(descriptor.displayName);
      EXPECT_TRUE(cursorSet.setCursor(*descriptor.defaultCursor));
    }
  }
  cursorSet.clearIfActive();
}

TEST(EditorShellTest, ReplayActionCommitPenPathCommitsDraftPathInPlace) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_TRUE(shell.valid());

  EditorShellTestAccess::ApplyReplayAction(shell,
                                           repro::ReproAction{
                                               .kind = repro::ReproAction::Kind::SetActiveTool,
                                               .tool = "pen",
                                           });
  ASSERT_TRUE(EditorShellTestAccess::ActiveToolIsPen(shell));

  shell.queueDocumentSpaceReplayInputForTesting(EditorShellDocumentReplayInput{
      .documentPoint = Vector2d(8.0, 9.0),
      .leftMouseDown = true,
      .leftMousePressed = true,
  });
  EditorShellTestAccess::ApplyPendingDocumentSpaceReplayInput(shell);
  shell.queueDocumentSpaceReplayInputForTesting(EditorShellDocumentReplayInput{
      .documentPoint = Vector2d(8.0, 9.0),
      .leftMouseReleased = true,
  });
  EditorShellTestAccess::ApplyPendingDocumentSpaceReplayInput(shell);

  shell.queueDocumentSpaceReplayInputForTesting(EditorShellDocumentReplayInput{
      .documentPoint = Vector2d(28.0, 19.0),
      .leftMouseDown = true,
      .leftMousePressed = true,
  });
  EditorShellTestAccess::ApplyPendingDocumentSpaceReplayInput(shell);
  shell.queueDocumentSpaceReplayInputForTesting(EditorShellDocumentReplayInput{
      .documentPoint = Vector2d(28.0, 19.0),
      .leftMouseReleased = true,
  });
  EditorShellTestAccess::ApplyPendingDocumentSpaceReplayInput(shell);
  ASSERT_TRUE(EditorShellTestAccess::PenToolIsDrafting(shell));

  EditorShellTestAccess::ApplyReplayAction(shell,
                                           repro::ReproAction{
                                               .kind = repro::ReproAction::Kind::CommitPenPath,
                                           });

  EXPECT_TRUE(EditorShellTestAccess::ActiveToolIsPen(shell));
  EXPECT_FALSE(EditorShellTestAccess::PenToolIsDrafting(shell));
  EXPECT_NE(EditorShellTestAccess::App(shell).document().document().source().find("<path"),
            std::string_view::npos);
}

TEST(EditorShellTest, ReplayStyleActionsUpdateSelectionAndActivePaintFallbacks) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_TRUE(shell.valid());
  auto target = EditorShellTestAccess::App(shell).document().document().querySelector("#target");
  ASSERT_TRUE(target.has_value());
  EditorShellTestAccess::App(shell).setSelection(*target);

  EditorShellTestAccess::ApplyReplayAction(shell,
                                           repro::ReproAction{
                                               .kind = repro::ReproAction::Kind::SetStyleProperty,
                                               .propertyName = "fill",
                                               .propertyValue = "#010203",
                                           });
  (void)EditorShellTestAccess::App(shell).flushFrame();
  target = EditorShellTestAccess::App(shell).document().document().querySelector("#target");
  ASSERT_TRUE(target.has_value());
  ASSERT_TRUE(target->getAttribute("style").has_value());
  EXPECT_NE(target->getAttribute("style")->str().find("fill: #010203"), std::string::npos);

  EditorShellTestAccess::ApplyReplayAction(shell,
                                           repro::ReproAction{
                                               .kind = repro::ReproAction::Kind::SetStyleProperty,
                                               .propertyName = "stroke",
                                               .propertyValue = "#040506",
                                           });
  (void)EditorShellTestAccess::App(shell).flushFrame();
  target = EditorShellTestAccess::App(shell).document().document().querySelector("#target");
  ASSERT_TRUE(target.has_value());
  ASSERT_TRUE(target->getAttribute("style").has_value());
  EXPECT_NE(target->getAttribute("style")->str().find("stroke: #040506"), std::string::npos);

  EditorShellTestAccess::ApplyReplayAction(shell,
                                           repro::ReproAction{
                                               .kind = repro::ReproAction::Kind::SetStyleProperty,
                                               .propertyName = "stroke-width",
                                               .propertyValue = "7.5",
                                           });
  (void)EditorShellTestAccess::App(shell).flushFrame();
  target = EditorShellTestAccess::App(shell).document().document().querySelector("#target");
  ASSERT_TRUE(target.has_value());
  ASSERT_TRUE(target->getAttribute("style").has_value());
  EXPECT_NE(target->getAttribute("style")->str().find("stroke-width: 7.5"), std::string::npos);

  EditorShellTestAccess::App(shell).clearSelection();
  EditorShellTestAccess::ApplyReplayAction(shell,
                                           repro::ReproAction{
                                               .kind = repro::ReproAction::Kind::SetStyleProperty,
                                               .propertyName = "stroke-width",
                                               .propertyValue = "not-a-number",
                                           });
  EXPECT_TRUE(EditorShellTestAccess::App(shell).document().queue().empty());
}

TEST(EditorShellTest, ConstructsFromSvgPathAndKeepsInvalidSourceEditable) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  const std::filesystem::path validPath = TempPathForTest("valid.svg");
  WriteTextFile(validPath, kInitialSvg);

  // INVARIANT: End the first shell before reusing its window and render device.
  {
    EditorShellOptions pathOptions;
    pathOptions.svgPath = validPath.string();
    EditorShell pathShell(window, std::move(pathOptions));

    ASSERT_TRUE(pathShell.valid());
    EXPECT_TRUE(EditorShellTestAccess::App(pathShell).hasDocument());
    ASSERT_TRUE(EditorShellTestAccess::App(pathShell).currentFilePath().has_value());
    EXPECT_EQ(*EditorShellTestAccess::App(pathShell).currentFilePath(), validPath.string());
  }

  EditorShell invalidShell(window, OptionsWithSource("<svg><rect></svg>", "broken.svg"));

  EXPECT_TRUE(invalidShell.valid());
  EXPECT_FALSE(EditorShellTestAccess::App(invalidShell).hasDocument());
  EXPECT_EQ(EditorShellTestAccess::Source(invalidShell).getText(), "<svg><rect></svg>");
}

/// SVG source with more elements than the parser accepts, optionally pretty-printed.
std::string SvgOverTheElementLimit(bool prettyPrinted = false) {
  std::string source = R"(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">)";
  for (int i = 0; i < 65'600; ++i) {
    source += prettyPrinted ? "\n  " : "";
    source += R"(<rect width="1" height="1"/>)";
  }
  return source + "</svg>";
}

TEST(EditorShellTest, DocumentThatFailsToLoadShowsANoticeOnTheCanvas) {
  struct Case {
    const char* name;
    std::string source;
  };
  for (const Case& item : {Case{"over-element-limit", SvgOverTheElementLimit()},
                           Case{"pretty-printed-over-limit", SvgOverTheElementLimit(true)},
                           Case{"malformed", "<svg><rect></svg>"}}) {
    SCOPED_TRACE(item.name);
    gui::EditorWindow window(TestWindowOptions(
        {.title = "Load failure", .initialWidth = 1280, .initialHeight = 700}, 1.0));
    ASSERT_TRUE(window.valid());
    EditorShell shell(window, OptionsWithSource(item.source, "broken.svg"));
    ASSERT_FALSE(EditorShellTestAccess::App(shell).hasDocument());
    ASSERT_FALSE(EditorShellTestAccess::SourcePaneVisible(shell));

    const ImGuiWindow* notice = nullptr;
    for (const tests::HangGuard guard; notice == nullptr && guard.active();) {
      RunShellFrame(window, shell);
      notice = ImGui::FindWindowByName("###canvas_load_failure");
      if (notice != nullptr && !notice->WasActive) {
        notice = nullptr;
      }
    }
    ASSERT_NE(notice, nullptr) << "the canvas is blank with no explanation";
    const ViewportState& viewport = shell.viewportForReadback();
    const Box2d pane(viewport.paneOrigin, viewport.paneOrigin + viewport.paneSize);
    const Box2d noticeRect =
        Box2d::FromXYWH(notice->Pos.x, notice->Pos.y, notice->Size.x, notice->Size.y);
    EXPECT_TRUE(pane.contains(noticeRect.topLeft) && pane.contains(noticeRect.bottomRight))
        << "notice " << noticeRect << " is not inside the canvas " << pane;
  }
}

TEST(EditorShellTest, LoadFailureNoticeShowsTheProblemInTheSourcePane) {
  gui::EditorWindow window(TestWindowOptions(
      {.title = "Load failure", .initialWidth = 1280, .initialHeight = 700}, 1.0));
  ASSERT_TRUE(window.valid());
  EditorShell shell(window, OptionsWithSource("<svg>\n  <rect>\n</svg>", "broken.svg"));
  // INVARIANT: The auto-sized notice settles after measuring the first frame; aim its button
  // only after that first measurement.
  std::optional<Box2d> button;
  std::optional<Box2d> previousButton;
  for (const tests::HangGuard guard;
       (!button.has_value() || button != previousButton) && guard.active();) {
    previousButton = button;
    RunShellFrame(window, shell);
    button = EditorShellTestAccess::LoadFailureRevealButtonRect(shell);
  }
  ASSERT_THAT(button, testing::Ne(std::nullopt));
  ASSERT_EQ(button, previousButton) << "the notice never settled";
  const Vector2d center = (button->topLeft + button->bottomRight) * 0.5;
  for (const bool down : {false, true, false}) {
    ImGui::GetIO().AddMousePosEvent(static_cast<float>(center.x), static_cast<float>(center.y));
    ImGui::GetIO().AddMouseButtonEvent(0, down);
    RunShellFrame(window, shell);
  }
  EXPECT_TRUE(EditorShellTestAccess::SourcePaneVisible(shell));
  const TextEditor& source = EditorShellTestAccess::Source(shell);
  const auto& diagnostics = source.sourceDiagnostics();
  const auto error =
      std::ranges::find(diagnostics, DiagnosticSeverity::Error, &SourceDiagnostic::severity);
  ASSERT_NE(error, diagnostics.end());
  EXPECT_THAT(source.getSelectedText(),
              testing::Eq(std::string_view("<svg>\n  <rect>\n</svg>")
                              .substr(error->range.start, error->range.end - error->range.start)));
  EXPECT_FALSE(EditorShellTestAccess::App(shell).hasDocument());
}

TEST(EditorShellTest, LoadFailureNoticeNamesTheElementLimitOrTheParseError) {
  EXPECT_EQ(
      internal::DocumentLoadFailureNoticeFor("Maximum element count exceeded", 4097),
      (internal::DocumentLoadFailureNotice{
          .title = "This document is too large to open",
          .detail = "The editor loads up to 65,536 elements, text runs and comments, and this "
                    "file passes that limit at line 4,097."}));
  EXPECT_EQ(
      internal::DocumentLoadFailureNoticeFor("Maximum element count exceeded", std::nullopt).detail,
      "The editor loads up to 65,536 elements, text runs and comments.");
  EXPECT_EQ(internal::DocumentLoadFailureNoticeFor("Mismatched closing tag", 3),
            (internal::DocumentLoadFailureNotice{.title = "This document could not be opened",
                                                 .detail = "Mismatched closing tag on line 3."}));
  EXPECT_EQ(internal::DocumentLoadFailureNoticeFor("", std::nullopt).detail,
            "The SVG could not be parsed.");
}

TEST(EditorShellTest, OpenSaveAndRevertUpdateDocumentAndSourceState) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  std::string error;
  {
    EditorShell invalidSaveShell(window, OptionsWithSource("<svg><rect></svg>", "broken-save.svg"));
    ASSERT_TRUE(invalidSaveShell.valid());
    EXPECT_FALSE(EditorShellTestAccess::TrySavePath(invalidSaveShell, "ignored.svg", &error));
    EXPECT_EQ(error, "No SVG document is loaded.");
  }

  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_TRUE(shell.valid());

  EditorShellTestAccess::SetShowSamplePicker(shell, true);

  error.clear();
  EXPECT_FALSE(
      EditorShellTestAccess::TryOpenPath(shell, TempPathForTest("missing.svg").string(), &error));
  EXPECT_EQ(error, "Could not open file.");
  EXPECT_TRUE(EditorShellTestAccess::ShowSamplePicker(shell));

  const std::filesystem::path invalidPath = TempPathForTest("invalid.svg");
  WriteTextFile(invalidPath, "<svg><rect></svg>");
  error.clear();
  EXPECT_FALSE(EditorShellTestAccess::TryOpenPath(shell, invalidPath.string(), &error));
  EXPECT_EQ(error, "Failed to parse SVG.");

  const std::filesystem::path openPath = TempPathForTest("opened.svg");
  constexpr std::string_view kOpenedSvg =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg"><rect id="opened"/></svg>)svg";
  WriteTextFile(openPath, kOpenedSvg);
  error.clear();
  EXPECT_TRUE(EditorShellTestAccess::TryOpenPath(shell, openPath.string(), &error)) << error;
  EXPECT_TRUE(EditorShellTestAccess::App(shell).hasDocument());
  EXPECT_NE(EditorShellTestAccess::Source(shell).getText().find("opened"), std::string::npos);
  EXPECT_FALSE(EditorShellTestAccess::ShowSamplePicker(shell));

  error.clear();
  EXPECT_FALSE(EditorShellTestAccess::TrySavePath(shell, "", &error));
  EXPECT_EQ(error, "Choose a file path.");

  const std::filesystem::path savePath = TempPathForTest("saved.svg");
  error.clear();
  EXPECT_TRUE(EditorShellTestAccess::TrySavePath(shell, savePath.string(), &error)) << error;
  EXPECT_NE(ReadTextFile(savePath).find("opened"), std::string::npos);
  EXPECT_FALSE(EditorShellTestAccess::App(shell).isDirty());

  error.clear();
  EXPECT_FALSE(EditorShellTestAccess::TrySavePath(
      shell, TempPathForTest("missing_directory/saved.svg").string(), &error));
  EXPECT_FALSE(error.empty());

  EditorShellTestAccess::Source(shell).setText("<svg>dirty</svg>");
  EditorShellTestAccess::App(shell).markDirty();
  EditorShellTestAccess::RequestRevert(shell);

  EXPECT_FALSE(EditorShellTestAccess::App(shell).isDirty());
  EXPECT_NE(EditorShellTestAccess::Source(shell).getText().find("opened"), std::string::npos);
}

TEST(EditorShellTest, GroupDispatchFlushesAtomicallyAndDeferredSampleWaitsForQueuedEdits) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  constexpr std::string_view kGroupableSvg = R"svg(<svg xmlns="http://www.w3.org/2000/svg">
    <rect id="a"/><circle id="b"/>
  </svg>)svg";
  EditorShell shell(window, OptionsWithSource(kGroupableSvg, "groupable.svg"));
  ASSERT_TRUE(shell.valid());
  EditorApp& app = EditorShellTestAccess::App(shell);
  const svg::SVGElement a = *app.document().document().querySelector("#a");
  const svg::SVGElement b = *app.document().document().querySelector("#b");
  app.setSelection(std::vector<svg::SVGElement>{a, b});

  ASSERT_TRUE(EditorShellTestAccess::TryApplyGroupOperation(shell, /*ungroup=*/false));
  EXPECT_FALSE(app.document().hasPendingMutations());
  ASSERT_EQ(app.selectedElements().size(), 1u);
  EXPECT_EQ(app.selectedElements().front().tryType(), svg::ElementType::G);

  ASSERT_TRUE(EditorShellTestAccess::TryApplyGroupOperation(shell, /*ungroup=*/true));
  EXPECT_FALSE(app.document().hasPendingMutations());
  ASSERT_EQ(app.selectedElements().size(), 2u);

  ASSERT_TRUE(app.groupSelection());
  ASSERT_TRUE(app.document().hasPendingMutations());
  EditorShellTestAccess::QueueSampleLoad(shell, "basic-shapes");
  EditorShellTestAccess::ProcessPendingSampleLoad(shell);
  EXPECT_EQ(EditorShellTestAccess::PendingSampleLoad(shell), "basic-shapes");
  EXPECT_FALSE(app.document().document().querySelector("polygon").has_value());

  ASSERT_TRUE(app.flushFrame());
  EditorShellTestAccess::ProcessPendingSampleLoad(shell);
  EXPECT_TRUE(EditorShellTestAccess::PendingSampleLoadNeedsConfirmation(shell));
  EXPECT_EQ(EditorShellTestAccess::PendingSampleLoad(shell), "basic-shapes");
  EditorShellTestAccess::ConfirmPendingSampleLoadDiscard(shell);
  EditorShellTestAccess::ProcessPendingSampleLoad(shell);
  EXPECT_TRUE(EditorShellTestAccess::PendingSampleLoad(shell).empty());
  EXPECT_TRUE(app.document().document().querySelector("polygon").has_value());
  EXPECT_FALSE(app.currentFilePath().has_value());
}

TEST(EditorShellTest, SampleLoadRequiresConfirmationForPendingSourceEdits) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kInitialSvg, "initial.svg"));
  ASSERT_TRUE(shell.valid());
  EditorShellTestAccess::Source(shell).setText("<svg>unsaved</svg>");
  EditorShellTestAccess::QueueSampleLoad(shell, "basic-shapes");

  EditorShellTestAccess::ProcessPendingSampleLoad(shell);

  EXPECT_TRUE(EditorShellTestAccess::PendingSampleLoadNeedsConfirmation(shell));
  EXPECT_EQ(EditorShellTestAccess::PendingSampleLoad(shell), "basic-shapes");
  EXPECT_FALSE(
      EditorShellTestAccess::App(shell).document().document().querySelector("polygon").has_value());

  EditorShellTestAccess::ConfirmPendingSampleLoadDiscard(shell);
  EditorShellTestAccess::ProcessPendingSampleLoad(shell);

  EXPECT_TRUE(EditorShellTestAccess::PendingSampleLoad(shell).empty());
  EXPECT_TRUE(
      EditorShellTestAccess::App(shell).document().document().querySelector("polygon").has_value());
}

TEST(EditorShellTest, NewerFileAndRevertRequestsCancelDeferredSampleReplacement) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kInitialSvg, "initial.svg"));
  ASSERT_TRUE(shell.valid());
  EditorShellTestAccess::QueueSampleLoad(shell, "basic-shapes");

  const std::filesystem::path openPath = TempPathForTest("sample-cancel-open.svg");
  constexpr std::string_view kOpenedSvg =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg"><rect id="newer-file"/></svg>)svg";
  WriteTextFile(openPath, kOpenedSvg);
  std::string error;
  ASSERT_TRUE(EditorShellTestAccess::TryOpenPath(shell, openPath.string(), &error)) << error;
  EXPECT_TRUE(EditorShellTestAccess::PendingSampleLoad(shell).empty());
  EXPECT_TRUE(EditorShellTestAccess::App(shell)
                  .document()
                  .document()
                  .querySelector("#newer-file")
                  .has_value());

  EditorShellTestAccess::QueueSampleLoad(shell, "gradients-clip");
  EditorShellTestAccess::Source(shell).setText("<svg>dirty</svg>");
  EditorShellTestAccess::App(shell).markDirty();
  EditorShellTestAccess::RequestRevert(shell);
  EXPECT_TRUE(EditorShellTestAccess::PendingSampleLoad(shell).empty());
  EXPECT_TRUE(EditorShellTestAccess::App(shell)
                  .document()
                  .document()
                  .querySelector("#newer-file")
                  .has_value());
}

TEST(EditorShellTest, OpeningDocumentClearsBufferedCanvasPress) {
  gui::EditorWindow window = MakeHiddenWindow();
  ASSERT_TRUE(window.valid());
  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_TRUE(shell.valid());
  EditorShellTestAccess::BufferPendingClick(shell, Vector2d(-500, 1000));
  const auto path = TempPathForTest("open-clears-pending-press.svg");
  WriteTextFile(path, kInitialSvg);
  std::string error;
  ASSERT_TRUE(EditorShellTestAccess::TryOpenPath(shell, path.string(), &error)) << error;
  EXPECT_FALSE(EditorShellTestAccess::HasPendingClick(shell));
}

TEST(EditorShellTest, OpeningDocumentDiscardsThePreviousDocumentDrag) {
  gui::EditorWindow window = MakeHiddenWindow();
  ASSERT_TRUE(window.valid());
  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_TRUE(shell.valid());
  EditorApp& app = EditorShellTestAccess::App(shell);
  const auto target = app.document().document().querySelector("#target");
  ASSERT_THAT(target, testing::Optional(testing::_));
  app.setSelection(*target);
  ASSERT_TRUE(EditorShellTestAccess::BeginSelectedShapeDrag(
      shell, Vector2d(30, 24), Box2d(Vector2d(10, 12), Vector2d(50, 36))));
  const auto path = TempPathForTest("open-clears-drag.svg");
  WriteTextFile(path, kInitialSvg);
  std::string error;
  ASSERT_TRUE(EditorShellTestAccess::TryOpenPath(shell, path.string(), &error)) << error;
  EXPECT_FALSE(EditorShellTestAccess::SelectToolIsDragging(shell));
  EXPECT_FALSE(app.isDirty());
}

TEST(EditorShellTest, ReturningFromFileDialogDiscardsQueuedAndHeldInput) {
  gui::EditorWindow window = MakeHiddenWindow();
  ASSERT_TRUE(window.valid());
  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_TRUE(shell.valid());
  ImGuiIO& io = ImGui::GetIO();
  io.MouseDown[0] = true;
  io.MouseClicked[0] = true;
  io.MouseDragMaxDistanceSqr[0] = 1000000.0f;
  io.AddMouseButtonEvent(0, true);
  io.AddKeyEvent(ImGuiMod_Ctrl, true);
  EditorShellTestAccess::BufferPendingClick(shell, Vector2d(-500, 1000));
  EditorShellTestAccess::ResetFileDialogInput(shell);
  EXPECT_FALSE(io.MouseDown[0]);
  EXPECT_FALSE(io.MouseClicked[0]);
  EXPECT_FALSE(EditorShellTestAccess::HasPendingClick(shell));
  window.beginFrame();
  EXPECT_FALSE(ImGui::IsMouseDown(0));
  EXPECT_FALSE(ImGui::IsMouseDragging(0));
  EXPECT_FALSE(io.KeyCtrl);
  window.endFrame();
}

TEST(EditorShellTest, FirstSelectionClickAfterDialogDoesNotMoveTheShape) {
  gui::EditorWindow window = MakeHiddenWindow();
  ASSERT_TRUE(window.valid());
  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_TRUE(shell.valid());
  EditorApp& app = EditorShellTestAccess::App(shell);
  const auto target = app.document().document().querySelector("#target");
  ASSERT_THAT(target, testing::Optional(testing::_));
  app.setSelection(*target);
  RunFramesUntilDisplayedSelectionBounds(window, shell);
  const std::string before(app.document().document().source());
  ImGuiIO& io = ImGui::GetIO();
  io.MouseDown[0] = true;
  io.MouseClickedPos[0] = ImVec2(-500, -500);
  io.MouseDragMaxDistanceSqr[0] = 1000000.0f;
  EditorShellTestAccess::ResetFileDialogInput(shell);
  RenderPaneMouseFrame(window, shell, Vector2d(30, 24), false);
  RenderPaneMouseFrame(window, shell, Vector2d(30, 24), true);
  RenderPaneMouseFrame(window, shell, Vector2d(30, 24), false);
  RunShellFrame(window, shell);
  EXPECT_EQ(app.document().document().source(), before);
  EXPECT_FALSE(app.isDirty());
  EXPECT_FALSE(EditorShellTestAccess::SelectToolIsDragging(shell));
  ASSERT_TRUE(EditorShellTestAccess::BeginSelectedShapeDrag(
      shell, Vector2d(30, 24), Box2d(Vector2d(10, 12), Vector2d(50, 36))));
  EditorShellTestAccess::MoveSelectedShapeDrag(shell, Vector2d(40, 30));
  EditorShellTestAccess::EndSelectedShapeDrag(shell, Vector2d(40, 30));
  std::string error;
  const auto path = TempPathForTest("post-dialog-drag.svg");
  bool saved = false;
  for (const tests::HangGuard guard; !saved && guard.active();) {
    RunShellFrame(window, shell);
    saved = EditorShellTestAccess::TrySavePath(shell, path.string(), &error);
  }
  ASSERT_TRUE(saved) << error;
  EXPECT_NE(app.document().document().source(), before);
  EditorShellTestAccess::RequestUndo(shell);
  for (const tests::HangGuard guard; guard.active();) {
    RunShellFrame(window, shell);
    const auto restored = app.document().document().querySelector("#target");
    if (restored && !restored->getAttribute("transform").has_value() &&
        EditorShellTestAccess::PendingHistoryActionCount(shell) == 0) {
      break;
    }
  }
  const auto restored = app.document().document().querySelector("#target");
  ASSERT_THAT(restored, testing::Optional(testing::_));
  EXPECT_THAT(restored->getAttribute("transform"), testing::Eq(std::nullopt));
}

TEST(EditorShellTest, BrowserSaveCompletionUsesCanonicalCleanBaseline) {
  gui::EditorWindow window = MakeHiddenWindow();
  ASSERT_TRUE(window.valid());
  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_TRUE(shell.valid());
  EditorShellTestAccess::StageBrowserSave(shell);
  EditorShellTestAccess::CompleteBrowserSave(shell);
  EXPECT_FALSE(EditorShellTestAccess::App(shell).isDirty());
  EXPECT_EQ(EditorShellTestAccess::App(shell).cleanSourceText(),
            EditorShellTestAccess::Source(shell).getText());
}

TEST(EditorShellTest, BrowserSaveCompletionDoesNotRenameAReplacementDocument) {
  gui::EditorWindow window = MakeHiddenWindow();
  ASSERT_TRUE(window.valid());
  EditorShell shell(window, OptionsWithSource(kInitialSvg, "old.svg"));
  ASSERT_TRUE(shell.valid());
  EditorShellTestAccess::StageBrowserSave(shell);
  const auto path = TempPathForTest("replacement.svg");
  WriteTextFile(path, kInitialSvg);
  std::string error;
  ASSERT_TRUE(EditorShellTestAccess::TryOpenPath(shell, path.string(), &error)) << error;
  EditorShellTestAccess::CompleteBrowserSave(shell);
  EXPECT_THAT(EditorShellTestAccess::App(shell).currentFilePath(),
              testing::Optional(path.string()));
  EXPECT_FALSE(EditorShellTestAccess::App(shell).isDirty());
}

TEST(EditorShellTest, BrowserDownloadDoesNotClaimThatPendingEditsReachedDisk) {
  gui::EditorWindow window = MakeHiddenWindow();
  ASSERT_TRUE(window.valid());
  EditorShell shell(window, OptionsWithSource(kInitialSvg, "original.svg"));
  ASSERT_TRUE(shell.valid());
  EditorApp& app = EditorShellTestAccess::App(shell);
  app.markDirty();
  EditorShellTestAccess::StageBrowserSave(shell);
  EditorShellTestAccess::CompleteBrowserSave(shell, BrowserFileDialog::Status::Downloaded);
  EXPECT_TRUE(app.isDirty());
  EXPECT_THAT(app.currentFilePath(), testing::Optional(testing::StrEq("original.svg")));
}

TEST(EditorShellTest, BrowserSaveCompletionTracksRevertOfSameFile) {
  gui::EditorWindow window = MakeHiddenWindow();
  ASSERT_TRUE(window.valid());
  EditorShell shell(window, OptionsWithSource(kInitialSvg, "saved.svg"));
  ASSERT_TRUE(shell.valid());
  EditorApp& app = EditorShellTestAccess::App(shell);
  const auto target = app.document().document().querySelector("#target");
  ASSERT_THAT(target, testing::Optional(testing::_));
  app.applyMutation(EditorCommand::SetAttributeCommand(*target, "x", "31"));
  ASSERT_TRUE(app.flushFrame());
  EditorShellTestAccess::StageBrowserSave(shell);
  EditorShellTestAccess::RequestRevert(shell);
  ASSERT_FALSE(app.isDirty());
  EditorShellTestAccess::CompleteBrowserSave(shell);
  EXPECT_TRUE(app.isDirty());
  EXPECT_NE(app.cleanSourceText(), EditorShellTestAccess::Source(shell).getText());
}

TEST(EditorShellTest, BrowserSaveCompletionPreservesNewEditsAndPointerGesture) {
  gui::EditorWindow window = MakeHiddenWindow();
  ASSERT_TRUE(window.valid());
  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_TRUE(shell.valid());
  EditorApp& app = EditorShellTestAccess::App(shell);
  const auto target = app.document().document().querySelector("#target");
  ASSERT_THAT(target, testing::Optional(testing::_));
  app.setSelection(*target);
  EditorShellTestAccess::StageBrowserSave(shell);
  ASSERT_TRUE(EditorShellTestAccess::BeginSelectedShapeDrag(
      shell, Vector2d(30, 24), Box2d(Vector2d(10, 12), Vector2d(50, 36))));
  app.applyMutation(EditorCommand::SetAttributeCommand(*target, "x", "31"));
  EditorShellTestAccess::CompleteBrowserSave(shell);
  EXPECT_TRUE(app.isDirty());
  EXPECT_TRUE(app.document().hasPendingMutations());
  EXPECT_TRUE(EditorShellTestAccess::SelectToolIsDragging(shell));
  EXPECT_THAT(app.currentFilePath(), testing::Optional(testing::StrEq("saved.svg")));
}

TEST(EditorShellTest, RevertRequestIgnoresGuardStates) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  // INVARIANT: End each shell before creating the next because they share the window's render
  // device.
  {
    EditorShell invalidShell(window, OptionsWithSource("<svg><rect></svg>", "broken.svg"));
    ASSERT_TRUE(invalidShell.valid());
    EditorShellTestAccess::RequestRevert(invalidShell);
    EXPECT_FALSE(EditorShellTestAccess::App(invalidShell).hasDocument());
  }

  {
    EditorShell cleanShell(window, OptionsWithSource(kInitialSvg, "clean.svg"));
    ASSERT_TRUE(cleanShell.valid());
    const std::string cleanSource = EditorShellTestAccess::Source(cleanShell).getText();
    EditorShellTestAccess::RequestRevert(cleanShell);
    EXPECT_EQ(EditorShellTestAccess::Source(cleanShell).getText(), cleanSource);
    EXPECT_FALSE(EditorShellTestAccess::App(cleanShell).isDirty());
  }

  EditorShell dirtyWithoutCleanSource(window, OptionsWithSource(kInitialSvg, "dirty.svg"));
  ASSERT_TRUE(dirtyWithoutCleanSource.valid());
  EditorShellTestAccess::Source(dirtyWithoutCleanSource).setText("<svg>dirty</svg>");
  EditorShellTestAccess::App(dirtyWithoutCleanSource).setCleanSourceText("");
  EditorShellTestAccess::App(dirtyWithoutCleanSource).markDirty();

  EditorShellTestAccess::RequestRevert(dirtyWithoutCleanSource);

  EXPECT_EQ(EditorShellTestAccess::Source(dirtyWithoutCleanSource).getText(), "<svg>dirty</svg>");
  EXPECT_TRUE(EditorShellTestAccess::App(dirtyWithoutCleanSource).isDirty());
}

TEST(EditorShellTest, DiagnosticSaveHonorsShellAuthorityAndHostDestination) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }
  const std::filesystem::path sentinel = TempPathForTest("diagnostic-sentinel.jsonl");
  const std::filesystem::path destination = TempPathForTest("diagnostic-output.jsonl");
  {
    std::ofstream output(sentinel);
    output << "dummy user data";
    ASSERT_TRUE(output.good());
  }
  std::error_code error;
  std::filesystem::remove(destination, error);
  ASSERT_FALSE(error) << error.message();
  {
    EditorShellOptions options = OptionsWithSource(kInitialSvg);
    options.allowFileSystemActions = false;
    options.diagnosticTelemetryOutputPath = destination.string();
    EditorShell shell(window, std::move(options));
    ASSERT_TRUE(shell.valid());
    CompositorDebugPanel& panel = EditorShellTestAccess::DiagnosticPanel(shell);
    CompositorDebugPanelTestAccess::setTelemetryPath(panel, sentinel.string());
    EXPECT_FALSE(CompositorDebugPanelTestAccess::saveTelemetry(panel));
    EXPECT_FALSE(std::filesystem::exists(destination));
  }
  {
    EditorShellOptions options = OptionsWithSource(kInitialSvg);
    options.diagnosticTelemetryOutputPath = destination.string();
    EditorShell shell(window, std::move(options));
    ASSERT_TRUE(shell.valid());
    CompositorDebugPanel& panel = EditorShellTestAccess::DiagnosticPanel(shell);
    CompositorDebugPanelTestAccess::setTelemetryPath(panel, sentinel.string());
    ASSERT_TRUE(CompositorDebugPanelTestAccess::saveTelemetry(panel));
    EXPECT_TRUE(std::filesystem::exists(destination));
  }
  std::ifstream victim(sentinel);
  const std::string after((std::istreambuf_iterator<char>(victim)),
                          std::istreambuf_iterator<char>());
  EXPECT_EQ(after, "dummy user data");
  victim.close();
  std::filesystem::remove(sentinel, error);
  EXPECT_FALSE(error) << error.message();
  std::filesystem::remove(destination, error);
  EXPECT_FALSE(error) << error.message();
}

TEST(EditorShellTest, SaveRequestsUseCurrentPathAndFallbackToSaveAs) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  const std::filesystem::path savePath = TempPathForTest("request_save.svg");
  // INVARIANT: End the first shell before reusing its window and render device.
  {
    EditorShell shell(window, OptionsWithSource(kInitialSvg, savePath.string()));
    ASSERT_TRUE(shell.valid());

    EditorShellTestAccess::RequestSave(shell);
    EXPECT_TRUE(std::filesystem::exists(savePath));
    EXPECT_NE(ReadTextFile(savePath).find("target"), std::string::npos);
  }

  EditorShell untitledShell(window, OptionsWithSource(kInitialSvg, ""));
  ASSERT_TRUE(untitledShell.valid());
  EditorShellTestAccess::App(untitledShell).setCurrentFilePath("");
  EditorShellTestAccess::RequestSaveAs(untitledShell, "choose a path");
  EditorShellTestAccess::RequestSave(untitledShell);
  EXPECT_TRUE(untitledShell.valid());
}

TEST(EditorShellTest, NativeViewportExportRetainsChosenPathUntilRendererIsReady) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kInitialSvg, "source.svg"));
  ASSERT_TRUE(shell.valid());
  EditorShellTestAccess::ConfigureViewport(shell, Box2d::FromXYWH(0.0, 0.0, 120.0, 80.0));
  const std::filesystem::path exportPath = TempPathForTest("native_deferred_viewport.svg");
  std::filesystem::remove(exportPath);

  EditorShellTestAccess::RequestExportViewportSvg(shell, /*includeOverlay=*/false);
  ASSERT_TRUE(EditorShellTestAccess::SaveFileModalRequested(shell));
  EditorShellTestAccess::QueueNativeSaveSelection(shell, exportPath.string());
  ASSERT_FALSE(EditorShellTestAccess::SaveFileModalRequested(shell));
  RenderWorker& renderer =
      EditorShellTestAccess::BeginDelayedRender(shell, std::chrono::milliseconds(500));
  ASSERT_TRUE(renderer.isBusy());

  std::string error;
  EXPECT_EQ(EditorShellTestAccess::TryPendingNativeSave(shell, &error),
            EditorShellTestAccess::NativeSaveOutcome::Deferred);
  EXPECT_THAT(EditorShellTestAccess::PendingNativeSavePath(shell),
              testing::Optional(exportPath.string()));
  EXPECT_TRUE(EditorShellTestAccess::PendingViewportExport(shell));
  EXPECT_FALSE(EditorShellTestAccess::SaveFileModalRequested(shell));
  EXPECT_FALSE(std::filesystem::exists(exportPath));

  renderer.cancelInFlight();
  ASSERT_TRUE(tests::WaitForNoRenderInFlight(renderer));
  std::ignore = renderer.pollResult();
  renderer.setReplayRenderDelayForTesting(std::chrono::milliseconds(0));

  error.clear();
  EXPECT_EQ(EditorShellTestAccess::TryPendingNativeSave(shell, &error),
            EditorShellTestAccess::NativeSaveOutcome::Saved)
      << error;
  EXPECT_FALSE(EditorShellTestAccess::PendingNativeSavePath(shell).has_value());
  EXPECT_FALSE(EditorShellTestAccess::PendingViewportExport(shell));
  EXPECT_FALSE(EditorShellTestAccess::SaveFileModalRequested(shell));
  ASSERT_TRUE(std::filesystem::exists(exportPath));
  EXPECT_NE(ReadTextFile(exportPath).find("target"), std::string::npos);
}

TEST(EditorShellTest, NativeViewportExportReportsPermanentErrorWithoutImGuiSaveDialog) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kInitialSvg, "source.svg"));
  ASSERT_TRUE(shell.valid());
  EditorShellTestAccess::ConfigureViewport(shell, Box2d::FromXYWH(0.0, 0.0, 120.0, 80.0));
  EditorShellTestAccess::RequestExportViewportSvg(shell, /*includeOverlay=*/false);
  const std::filesystem::path invalidPath =
      TempPathForTest("native_save_missing_directory/viewport.svg");
  EditorShellTestAccess::QueueNativeSaveSelection(shell, invalidPath.string());

  std::string error;
  EXPECT_EQ(EditorShellTestAccess::TryPendingNativeSave(shell, &error),
            EditorShellTestAccess::NativeSaveOutcome::Failed);
  EXPECT_FALSE(error.empty());
  EXPECT_FALSE(EditorShellTestAccess::PendingNativeSavePath(shell).has_value());
  EXPECT_FALSE(EditorShellTestAccess::PendingViewportExport(shell));
  EXPECT_FALSE(EditorShellTestAccess::SaveFileModalRequested(shell));
}

TEST(EditorShellTest, NativeViewportExportTimesOutWithoutReopeningImGuiSaveDialog) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kInitialSvg, "source.svg"));
  ASSERT_TRUE(shell.valid());
  EditorShellTestAccess::RequestExportViewportSvg(shell, /*includeOverlay=*/false);
  EditorShellTestAccess::QueueNativeSaveSelection(shell, TempPathForTest("timed_out.svg").string());
  EditorShellTestAccess::ExpirePendingNativeSave(shell);

  std::string error;
  EXPECT_EQ(EditorShellTestAccess::TryPendingNativeSave(shell, &error),
            EditorShellTestAccess::NativeSaveOutcome::Failed);
  EXPECT_THAT(error, testing::HasSubstr("timed out"));
  EXPECT_FALSE(EditorShellTestAccess::PendingNativeSavePath(shell).has_value());
  EXPECT_FALSE(EditorShellTestAccess::PendingViewportExport(shell));
  EXPECT_FALSE(EditorShellTestAccess::SaveFileModalRequested(shell));
}

TEST(EditorShellTest, ViewportSvgExportRequestsAndWritesCroppedSvg) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  const std::filesystem::path exportPath = TempPathForTest("viewport.svg");
  std::string error;
  {
    EditorShell invalidShell(window, OptionsWithSource("<svg><rect></svg>", "broken.svg"));
    ASSERT_TRUE(invalidShell.valid());
    EditorShellTestAccess::RequestExportViewportSvg(invalidShell, /*includeOverlay=*/false);
    EXPECT_FALSE(EditorShellTestAccess::TryExportViewportSvgToPath(invalidShell,
                                                                   exportPath.string(), &error));
    EXPECT_EQ(error, "No document is open to export.");
  }

  const std::filesystem::path sourcePath = TempPathForTest("source.svg");
  EditorShell shell(window, OptionsWithSource(kInitialSvg, sourcePath.string()));
  ASSERT_TRUE(shell.valid());
  EditorShellTestAccess::ConfigureViewport(shell, Box2d::FromXYWH(0.0, 0.0, 120.0, 80.0));

  EditorShellTestAccess::RequestExportViewportSvg(shell, /*includeOverlay=*/false);
  EXPECT_TRUE(EditorShellTestAccess::PendingViewportExport(shell));
  EXPECT_FALSE(EditorShellTestAccess::PendingViewportExportOverlay(shell));

  EditorShellTestAccess::RequestExportViewportSvg(shell, /*includeOverlay=*/true, "try again");
  EXPECT_TRUE(EditorShellTestAccess::PendingViewportExport(shell));
  EXPECT_TRUE(EditorShellTestAccess::PendingViewportExportOverlay(shell));

  error.clear();
  EXPECT_TRUE(EditorShellTestAccess::TryExportViewportSvgToPath(shell, exportPath.string(), &error))
      << error;
  EXPECT_FALSE(EditorShellTestAccess::PendingViewportExport(shell));
  EXPECT_FALSE(EditorShellTestAccess::PendingViewportExportOverlay(shell));
  const std::string exported = ReadTextFile(exportPath);
  EXPECT_NE(exported.find("<svg"), std::string::npos);
  EXPECT_NE(exported.find("target"), std::string::npos);

  error.clear();
  EditorShellTestAccess::RequestExportViewportSvg(shell, /*includeOverlay=*/false);
  EXPECT_FALSE(EditorShellTestAccess::TryExportViewportSvgToPath(
      shell, TempPathForTest("missing_directory/viewport.svg").string(), &error));
  EXPECT_FALSE(error.empty());
}

namespace {
void ClickAt(gui::EditorWindow& window, EditorShell& shell, const ImVec2& pos);
}
TEST(EditorShellTest, SessionUiReusesUnchangedGlyphsAndGeometry) {
  auto window = MakeHiddenWindow();
  ASSERT_TRUE(window.valid());
  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_TRUE(shell.valid());
  RunShellFrame(window, shell);
  window.beginFrame();
  auto& list = *ImGui::GetForegroundDrawList();
  const auto first = list.IdxBuffer.Size;
  list.AddText(ImVec2(40, 60), IM_COL32_WHITE, "SVG  100%  Recording");
  list.AddRectFilled(ImVec2(40, 90), ImVec2(240, 120), IM_COL32_WHITE, 4);
  const Box2d crop = Box2d::FromXYWH(0, 0, 300, 160);
  const auto expected = CaptureSessionUiShapes(list, first, crop, {});
  ASSERT_FALSE(expected.empty());
  const auto start = std::chrono::steady_clock::now();
  for (int i = 0; i < 100; ++i) {
    ASSERT_EQ(CaptureSessionUiShapes(list, first, crop, {}), expected);
  }
  const auto before = std::chrono::steady_clock::now();
  SessionUiShapeCache cache;
  for (int i = 0; i < 100; ++i) {
    ASSERT_EQ(cache.capture(list, first, crop, {}), expected);
  }
  const auto after = std::chrono::steady_clock::now();
  RecordProperty("uncached_ui_us",
                 std::chrono::duration_cast<std::chrono::microseconds>(before - start).count());
  RecordProperty("cached_ui_us",
                 std::chrono::duration_cast<std::chrono::microseconds>(after - before).count());
  list.AddCircleFilled(ImVec2(20, 20), 8, IM_COL32_WHITE);
  EXPECT_NE(cache.capture(list, first, crop, {}), expected);
  window.endFrame();
}

// INVARIANT: The Firefox screenshot consumer needs each seek to present before readback.
TEST(EditorShellTest, DISABLED_ComparePreviewScreenshots) {
  const char* fixture = std::getenv("DONNER_PREVIEW_SVG");
  const char* directory = std::getenv("TEST_UNDECLARED_OUTPUTS_DIR");
  ASSERT_NE(fixture, nullptr);
  ASSERT_NE(directory, nullptr);
  const std::filesystem::path output(directory);
  std::ifstream samples(output / "samples.txt");
  std::ofstream report(output / "comparison.tsv");
  report << "index\tseconds\tdifferent_pixels\n";
  int width = 0, height = 0;
  ASSERT_TRUE(samples >> width >> height);
  ASSERT_GT(width, 0);
  ASSERT_GT(height, 0);
  gui::EditorWindow window(TestWindowOptions({.title = "SVG preview comparison",
                                              .initialWidth = width + 640,
                                              .initialHeight = height + 160,
                                              .forceOffscreenRenderTarget = true,
                                              .enableFramebufferReadback = true},
                                             1.0));
  ASSERT_TRUE(window.valid());
  EditorShell shell(window, OptionsWithSource(ReadTextFile(fixture)));
  EditorShellTestAccess::DropBackgroundFontPreviews(shell);
  RunShellFrame(window, shell);
  EditorShellTestAccess::SetAnimationPreview(shell, true);
  // INVARIANT: Pause before waiting so animation does not replace the target frame during polling.
  EditorShellTestAccess::SeekPausedPreview(shell, 0.0);
  ASSERT_TRUE(tests::WaitUntil([&] {
    RunShellFrame(window, shell);
    return EditorShellTestAccess::PreviewInputReady(shell);
  }));
  auto view = shell.viewportForReadback();
  ASSERT_GT(view.documentViewBox.width(), 0);
  view.zoom = width / view.documentViewBox.width();
  view.panDocPoint = view.documentViewBox.topLeft;
  view.panScreenPoint = Vector2d(std::ceil((view.paneOrigin.x + 1) / 32) * 32,
                                 std::ceil((view.paneOrigin.y + 1) / 32) * 32);
  ASSERT_NEAR(view.imageScreenRect().height(), height, 0.01);
  ASSERT_TRUE((Box2d(view.paneOrigin, view.paneOrigin + view.paneSize))
                  .contains(view.imageScreenRect().bottomRight));
  shell.overrideViewportForReplay(view);
  int index = 0;
  double seconds;
  while (samples >> seconds) {
    SCOPED_TRACE(seconds);
    EditorShellTestAccess::SeekPausedPreview(shell, seconds);
    ASSERT_TRUE(tests::WaitUntil([&] {
      RunShellFrame(window, shell);
      return EditorShellTestAccess::PreviewInputReady(shell) &&
             EditorShellTestAccess::App(shell).document().document().currentTime() == seconds;
    }));
    const auto frame = CaptureShellFrame(window, shell, true);
    ASSERT_FALSE(frame.empty());
    const auto rect = shell.viewportForReadback().imageScreenRect();
    const auto bitmap =
        tests::CropBitmap(frame, Vector2i(std::lround(rect.topLeft.x), std::lround(rect.topLeft.y)),
                          Vector2i(width, height));
    const auto actual = output / std::format("donner-{}.png", index);
    ASSERT_TRUE(svg::RendererImageIO::writeRgbaPixelsToPngFile(actual.c_str(), bitmap.pixels, width,
                                                               height, bitmap.rowBytes / 4));
    auto reference = svg::RendererImageTestUtils::readRgbaImageFromPngFile(
        (output / std::format("firefox-{}.png", index)).c_str());
    ASSERT_TRUE(reference);
    svg::RendererBitmap expected{Vector2i(reference->width, reference->height),
                                 std::move(reference->data), reference->strideInPixels * 4u,
                                 svg::AlphaType::Unpremultiplied};
    int different = -1;
    tests::CompareBitmapToBitmap(bitmap, expected, std::format("seek-{}", index),
                                 tests::PixelmatchIdentityParams(), &different);
    report << index << '\t' << seconds << '\t' << different << '\n';
    ++index;
  }
  EXPECT_GT(index, 0);
}
TEST(EditorShellTest, PreviewTransportSeeksForwardAndBackwardWhilePaused) {
  gui::EditorWindow window(TestWindowOptions({.title = "Preview transport",
                                              .initialWidth = 1200,
                                              .initialHeight = 720,
                                              .forceOffscreenRenderTarget = true,
                                              .enableFramebufferReadback = true},
                                             1.0));
  ASSERT_TRUE(window.valid());
  constexpr std::string_view source =
      R"(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <rect width="100" height="100"><animate attributeName="fill" values="red;blue"
      dur="10s" calcMode="discrete" repeatCount="indefinite"/></rect></svg>)";
  EditorShell shell(window, OptionsWithSource(source));
  RunShellFrame(window, shell);
  EditorShellTestAccess::SetAnimationPreview(shell, true);
  auto settle = [&] {
    for (int i = 0; i < 200; ++i) {
      RunShellFrame(window, shell);
      if (EditorShellTestAccess::PreviewInputReady(shell)) {
        return;
      }
    }
  };
  settle();
  RunShellFrame(window, shell);
  const auto* bar = ImGui::FindWindowByName("##preview_transport");
  ASSERT_NE(bar, nullptr);
  const float y = bar->Pos.y + bar->Size.y * 0.5f;
  auto click = [&](float x) {
    ClickAt(window, shell, {bar->Pos.x + x, y});
    settle();
  };
  click(30);
  click(bar->Size.x * 0.63f);
  auto& doc = EditorShellTestAccess::App(shell).document();
  const double later = doc.document().currentTime();
  EXPECT_GT(later, 5);
  click(bar->Size.x * 0.3f);
  const double earlier = doc.document().currentTime();
  EXPECT_GT(earlier, 0);
  EXPECT_LT(earlier, later);
  EditorShellTestAccess::AdvanceAnimationPreview(shell, PreviewSteadyClockSeconds() + 5);
  EXPECT_DOUBLE_EQ(doc.document().currentTime(), earlier);
  if (const char* dir = std::getenv("TEST_UNDECLARED_OUTPUTS_DIR")) {
    const auto frame = CaptureShellFrame(window, shell);
    const auto path = std::filesystem::path(dir) / "preview-transport.png";
    EXPECT_TRUE(svg::RendererImageIO::writeRgbaPixelsToPngFile(
        path.c_str(), frame.pixels, frame.dimensions.x, frame.dimensions.y, frame.rowBytes / 4));
  }
  click(30);
  EditorShellTestAccess::AdvanceAnimationPreview(shell, PreviewSteadyClockSeconds() + 6);
  EXPECT_GT(doc.document().currentTime(), earlier);
  EXPECT_EQ(doc.document().source(), source);
}

TEST(EditorShellTest, SessionExportPreservesDocumentPathAndDirtyState) {
  gui::EditorWindow window(TestWindowOptions({.title = "Session recording toolbar",
                                              .initialWidth = 800,
                                              .initialHeight = 600,
                                              .forceOffscreenRenderTarget = true,
                                              .enableFramebufferReadback = true},
                                             kTestContentScale));
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kInitialSvg, "source.svg"));
  ASSERT_TRUE(shell.valid());
  EditorApp& app = EditorShellTestAccess::App(shell);
  RunShellFrame(window, shell);
  EditorShellTestAccess::OpenRecordingToolbar(shell);
  RunShellFrame(window, shell);
  RunShellFrame(window, shell);
  ASSERT_FALSE(EditorShellTestAccess::SessionHasFrame(shell));
  const auto* toolbar = ImGui::FindWindowByName("##session_recording_toolbar");
  ASSERT_NE(toolbar, nullptr);
  const Box2d art = SessionSvgRecording::CaptureRegion(shell.viewportForReadback(), {});
  EXPECT_NEAR(toolbar->Pos.x, art.topLeft.x, 1.0);
  ASSERT_LE(toolbar->Pos.y + toolbar->Size.y, art.topLeft.y);
  if (const char* directory = std::getenv("TEST_UNDECLARED_OUTPUTS_DIR")) {
    const auto frame = CaptureShellFrame(window, shell);
    const auto file = std::filesystem::path(directory) / "recording-toolbar.png";
    EXPECT_TRUE(svg::RendererImageIO::writeRgbaPixelsToPngFile(
        file.c_str(), frame.pixels, frame.dimensions.x, frame.dimensions.y, frame.rowBytes / 4));
  }
  ClickAt(window, shell, {toolbar->Pos.x + toolbar->Size.x - 24, toolbar->Pos.y + 20});
  RunShellFrame(window, shell);
  EXPECT_FALSE(toolbar->Active);
  EditorShellTestAccess::OpenRecordingToolbar(shell);
  RunShellFrame(window, shell);
  ClickAt(window, shell, ImVec2(toolbar->Pos.x + 24, toolbar->Pos.y + 20));
  ASSERT_TRUE(EditorShellTestAccess::CountingDown(shell));
  EXPECT_FALSE(EditorShellTestAccess::SessionHasFrame(shell));
  ImGui::GetIO().AddKeyEvent(ImGuiKey_Escape, true);
  RunShellFrame(window, shell);
  EXPECT_FALSE(EditorShellTestAccess::CountingDown(shell));
  EXPECT_FALSE(EditorShellTestAccess::SaveFileModalRequested(shell));
  ImGui::GetIO().AddKeyEvent(ImGuiKey_Escape, false);
  RunShellFrame(window, shell);
  ClickAt(window, shell, ImVec2(toolbar->Pos.x + 24, toolbar->Pos.y + 20));
  ASSERT_TRUE(tests::WaitUntil([&] {
    window.pollIdleGpu();
    RunShellFrame(window, shell);
    return EditorShellTestAccess::SessionHasFrame(shell);
  }));
  ASSERT_TRUE(EditorShellTestAccess::ArmEyedropper(shell, false));
  const auto center = (art.topLeft + art.bottomRight) * 0.5;
  ImGui::GetIO().AddMousePosEvent(center.x, center.y);
  ASSERT_TRUE(tests::WaitUntil([&] {
    RunShellFrame(window, shell);
    return EditorShellTestAccess::RecordedLoupe(shell);
  }));
  if (const char* directory = std::getenv("TEST_UNDECLARED_OUTPUTS_DIR")) {
    const auto frame = CaptureShellFrame(window, shell);
    EXPECT_TRUE(svg::RendererImageIO::writeRgbaPixelsToPngFile(
        (std::filesystem::path(directory) / "recording-active.png").c_str(), frame.pixels,
        frame.dimensions.x, frame.dimensions.y, frame.rowBytes / 4));
  }
  app.markDirty();
  RunShellFrame(window, shell);
  ImGui::GetIO().AddKeyEvent(ImGuiKey_Escape, true);
  RunShellFrame(window, shell);
  ASSERT_TRUE(EditorShellTestAccess::SaveFileModalRequested(shell));

  std::string error;
  const auto exportPath = TempPathForTest("session.svg");
  EditorShellTestAccess::QueueNativeSaveSelection(shell, exportPath.string());
  EXPECT_EQ(EditorShellTestAccess::TryPendingNativeSave(shell, &error),
            EditorShellTestAccess::NativeSaveOutcome::Saved)
      << error;
  const std::string recording = ReadTextFile(exportPath);
  EXPECT_THAT(recording, testing::Not(testing::HasSubstr("<image")));
  EXPECT_THAT(recording, testing::HasSubstr("id=\"artwork0\""));
  EXPECT_THAT(recording, testing::Not(testing::HasSubstr("data:image/png")));
  EXPECT_TRUE(app.isDirty());
  EXPECT_THAT(app.currentFilePath(), testing::Optional(testing::StrEq("source.svg")));
}

TEST(EditorShellTest, ViewportSvgExportRequestUsesUntitledDocument) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kInitialSvg, ""));
  ASSERT_TRUE(shell.valid());
  EditorShellTestAccess::App(shell).setCurrentFilePath("");

  EditorShellTestAccess::RequestExportViewportSvg(shell, /*includeOverlay=*/false);

  EXPECT_TRUE(EditorShellTestAccess::PendingViewportExport(shell));
  EXPECT_FALSE(EditorShellTestAccess::PendingViewportExportOverlay(shell));
}

TEST(EditorShellTest, DiagnosticsLoggingHonorsEnvironmentTargets) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_TRUE(shell.valid());

  FrameCostBreakdown frameCost;
  frameCost.overlay.captureMs = 2.0;
  frameCost.compositedUpload.uploadMs = 3.0;
  frameCost.compositedRender.cachedMs = 4.0;

  unsetenv("DONNER_EDITOR_RESOURCE_LOG");
  unsetenv("DONNER_EDITOR_FRAME_MISS_LOG");
  EditorShellTestAccess::MaybeLogResourceDiagnostics(shell, frameCost);
  EXPECT_EQ(EditorShellTestAccess::ResourceDiagnosticsFrame(shell), 0u);

  setenv("DONNER_EDITOR_RESOURCE_LOG", "1", /*overwrite=*/1);
  EditorShellTestAccess::MaybeLogResourceDiagnostics(shell, frameCost);
  EXPECT_EQ(EditorShellTestAccess::ResourceDiagnosticsFrame(shell), 1u);
  EditorShellTestAccess::MaybeLogResourceDiagnostics(shell, frameCost);
  EXPECT_EQ(EditorShellTestAccess::ResourceDiagnosticsFrame(shell), 2u);
  for (int frame = 3; frame <= 60; ++frame) {
    EditorShellTestAccess::MaybeLogResourceDiagnostics(shell, frameCost);
  }
  EXPECT_EQ(EditorShellTestAccess::ResourceDiagnosticsFrame(shell), 60u);
  unsetenv("DONNER_EDITOR_RESOURCE_LOG");

  const std::filesystem::path telemetryPath = TempPathForTest("frame_miss.jsonl");
  std::filesystem::remove(telemetryPath);
  setenv("DONNER_EDITOR_FRAME_MISS_LOG", telemetryPath.string().c_str(), /*overwrite=*/1);
  EditorShellTestAccess::MaybeLogFrameMissTelemetry(shell, frameCost);
  EXPECT_FALSE(std::filesystem::exists(telemetryPath));

  EditorShellTestAccess::NoteFrameDelta(shell, 25.0f);
  setenv("DONNER_EDITOR_FRAME_MISS_LOG", "false", /*overwrite=*/1);
  EditorShellTestAccess::MaybeLogFrameMissTelemetry(shell, frameCost);
  EXPECT_FALSE(std::filesystem::exists(telemetryPath));

  setenv("DONNER_EDITOR_FRAME_MISS_LOG", telemetryPath.string().c_str(), /*overwrite=*/1);
  EditorShellTestAccess::MaybeLogFrameMissTelemetry(shell, frameCost);
  EXPECT_NE(ReadTextFile(telemetryPath).find("frame_budget_miss"), std::string::npos);

  for (std::string_view stderrTarget : {"", "1", "true", "stderr"}) {
    setenv("DONNER_EDITOR_FRAME_MISS_LOG", std::string(stderrTarget).c_str(), /*overwrite=*/1);
    EditorShellTestAccess::MaybeLogFrameMissTelemetry(shell, frameCost);
    EXPECT_FALSE(EditorShellTestAccess::FrameMissTelemetryWriteErrorLogged(shell));
  }

  setenv("DONNER_EDITOR_FRAME_MISS_LOG", "0", /*overwrite=*/1);
  EditorShellTestAccess::MaybeLogFrameMissTelemetry(shell, frameCost);
  EXPECT_FALSE(EditorShellTestAccess::FrameMissTelemetryWriteErrorLogged(shell));

  unsetenv("DONNER_EDITOR_FRAME_MISS_LOG");
  setenv("DONNER_EDITOR_RESOURCE_LOG", "1", /*overwrite=*/1);
  EditorShellTestAccess::MaybeLogFrameMissTelemetry(shell, frameCost);
  EXPECT_FALSE(EditorShellTestAccess::FrameMissTelemetryWriteErrorLogged(shell));
  unsetenv("DONNER_EDITOR_RESOURCE_LOG");

  const std::filesystem::path badTelemetryPath =
      TempPathForTest("missing_directory/frame_miss.jsonl");
  setenv("DONNER_EDITOR_FRAME_MISS_LOG", badTelemetryPath.string().c_str(), /*overwrite=*/1);
  EditorShellTestAccess::MaybeLogFrameMissTelemetry(shell, frameCost);
  EXPECT_TRUE(EditorShellTestAccess::FrameMissTelemetryWriteErrorLogged(shell));
  unsetenv("DONNER_EDITOR_FRAME_MISS_LOG");
}

TEST(EditorShellTest, SourceFocusAndStyleDecorationsTrackSelectionAndDirtySource) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kStyledSvg, "styled.svg"));
  ASSERT_TRUE(shell.valid());
  auto target = EditorShellTestAccess::App(shell).document().document().querySelector("#target");
  ASSERT_TRUE(target.has_value());
  EditorShellTestAccess::App(shell).setSelection(*target);

  EXPECT_TRUE(EditorShellTestAccess::HighlightSelectionSourceIfNeeded(shell));
  EditorShellTestAccess::SetSourceFocusMode(shell, true);
  EXPECT_TRUE(EditorShellTestAccess::SourceFocusMode(shell));
  EXPECT_TRUE(EditorShellTestAccess::Source(shell).hasFocusPartition());

  EXPECT_TRUE(WaitForStyleSourceDecorations(shell));
  EXPECT_GT(EditorShellTestAccess::StyleSourceContributionCount(shell), 0u);
  EXPECT_GT(EditorShellTestAccess::Source(shell).sourceStyleDecorations().size(), 0u);

  const std::size_t contributionCount = EditorShellTestAccess::StyleSourceContributionCount(shell);
  EditorShellTestAccess::UpdateSourceStyleDecorations(shell);
  EXPECT_EQ(EditorShellTestAccess::StyleSourceContributionCount(shell), contributionCount);

  TextEditor& source = EditorShellTestAccess::Source(shell);
  source.setSelection(Coordinates(0, 0), Coordinates(0, 0));
  source.insertText(" ");
  EditorShellTestAccess::UpdateSourceStyleDecorations(shell);
  EXPECT_FALSE(EditorShellTestAccess::StyleSourceDecorationsValid(shell));
  EXPECT_TRUE(source.sourceStyleDecorations().empty());
}

TEST(EditorShellTest, SourceStyleAnnotationAdoptionDoesNotWaitForDocumentWriter) {
  gui::EditorWindow window = MakeHiddenWindow();
  ASSERT_THAT(window.valid(), testing::IsTrue());
  EditorShell shell(window, OptionsWithSource(kStyledSvg, "styled.svg"));
  ASSERT_THAT(shell.valid(), testing::IsTrue());
  auto& document = EditorShellTestAccess::App(shell).document().document();
  document.setThreadingMode(svg::ThreadingMode::ConcurrentDom);
  EditorShellTestAccess::StageReadyStyleAnnotationsForCurrentSource(shell);

  std::promise<void> acquired;
  std::promise<void> release;
  auto released = release.get_future();
  bool writerDeadlineExpired = false;
  std::thread writer([&] {
    auto access = document.writeAccess();
    acquired.set_value();
    writerDeadlineExpired = released.wait_for(std::chrono::seconds(2)) != std::future_status::ready;
  });
  acquired.get_future().wait();
  EditorShellTestAccess::UpdateSourceStyleDecorations(shell);
  const bool adoptedBeforeRelease = EditorShellTestAccess::StyleSourceDecorationsValid(shell);
  release.set_value();
  writer.join();

  EXPECT_THAT(writerDeadlineExpired, testing::IsFalse())
      << "source annotation adoption blocked behind the document writer";
  EXPECT_THAT(adoptedBeforeRelease, testing::IsFalse());
  EditorShellTestAccess::UpdateSourceStyleDecorations(shell);
  EXPECT_THAT(EditorShellTestAccess::StyleSourceDecorationsValid(shell), testing::IsTrue())
      << "the ready annotation result must survive deferral";
}

TEST(EditorShellTest, StaleTransformAnnotationResultKeepsRefreshPending) {
  gui::EditorWindow window = MakeHiddenWindow();
  ASSERT_THAT(window.valid(), testing::IsTrue());
  EditorShell shell(window, OptionsWithSource(kStyledSvg, "styled.svg"));
  ASSERT_THAT(shell.valid(), testing::IsTrue());
  EditorApp& app = EditorShellTestAccess::App(shell);
  const auto target = app.document().document().querySelector("#target");
  ASSERT_THAT(target, testing::Optional(testing::_));
  const std::uint64_t revision = app.document().nonTransformRevision();
  EditorShellTestAccess::StageReadyStyleAnnotationsForCurrentSource(shell);
  const std::uint64_t sourceVersion = app.document().document().sourceVersion();
  app.applyMutation(
      EditorCommand::SetTransformCommand(*target, Transform2d::Translate(Vector2d(1, 0))));
  ASSERT_THAT(app.flushFrame(), testing::IsTrue());
  EXPECT_THAT(app.document().nonTransformRevision(), testing::Eq(revision));
  const auto writeback =
      app.document().document().setElementAttribute(*target, "transform", "translate(1)");
  ASSERT_THAT(writeback.applied, testing::IsTrue());
  EXPECT_THAT(app.document().document().sourceVersion(), testing::Gt(sourceVersion));
  EXPECT_THAT(app.document().nonTransformRevision(), testing::Eq(revision));
  TextEditor& source = EditorShellTestAccess::Source(shell);
  source.setText(internal::CanonicalizeForTextEditor(app.document().document().source()));
  source.resetTextChanged();
  source.beginSourceStyleDecorationRefresh(app.document().documentGeneration(), revision);
  EditorShellTestAccess::UpdateSourceStyleDecorations(shell);
  EXPECT_THAT(source.setSourceStyleDecorations({}), testing::IsTrue())
      << "Discarding only an obsolete transform-source result must keep the refresh pending";

  app.applyMutation(EditorCommand::SetAttributeCommand(*target, "id", "changed-target"));
  ASSERT_THAT(app.flushFrame(), testing::IsTrue());
  EXPECT_THAT(app.document().nonTransformRevision(), testing::Gt(revision));
}

TEST(EditorShellTest, SourceStyleDecorationsDiscardReplacedDocumentResult) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kStyledSvg, "styled.svg"));
  ASSERT_TRUE(shell.valid());
  ASSERT_TRUE(WaitForStyleSourceDecorations(shell));
  ASSERT_GT(EditorShellTestAccess::StyleSourceContributionCount(shell), 0u);

  ASSERT_TRUE(EditorShellTestAccess::App(shell).document().loadFromString(kStyledSvg));
  TextEditor& source = EditorShellTestAccess::Source(shell);
  source.setText(internal::CanonicalizeForTextEditor(kStyledSvg));
  source.resetTextChanged();
  EditorShellTestAccess::UpdateSourceStyleDecorations(shell);
  EXPECT_FALSE(EditorShellTestAccess::StyleSourceDecorationsValid(shell));
  EXPECT_TRUE(source.sourceStyleDecorations().empty());

  constexpr std::string_view kReplacementSvg = R"svg(
<svg xmlns="http://www.w3.org/2000/svg">
  <g id="replacement"/>
</svg>
)svg";
  ASSERT_TRUE(EditorShellTestAccess::App(shell).document().loadFromString(kReplacementSvg));
  source.setText(internal::CanonicalizeForTextEditor(kReplacementSvg));
  source.resetTextChanged();

  ASSERT_TRUE(WaitForStyleSourceDecorations(shell));
  EXPECT_EQ(EditorShellTestAccess::StyleSourceDecorationDocumentGeneration(shell),
            EditorShellTestAccess::App(shell).document().documentGeneration());
  EXPECT_EQ(EditorShellTestAccess::StyleSourceContributionCount(shell), 0u);
  EXPECT_TRUE(source.sourceStyleDecorations().empty());
}

TEST(EditorShellTest, ValidStyleSourceEditRequestsCanvasRenderWithoutCanvasClick) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "Hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kStyledSvg, "styled.svg"));
  ASSERT_THAT(shell.valid(), testing::Eq(true));

  TextEditor& source = EditorShellTestAccess::Source(shell);
  source.resetTextChanged();
  const std::size_t declarationOffset = source.getText().find("fill: red");
  ASSERT_THAT(declarationOffset, testing::Ne(std::string::npos));
  const std::size_t colorOffset = declarationOffset + 6u;
  source.setSelection(source.getCoordinatesAtByteOffset(colorOffset),
                      source.getCoordinatesAtByteOffset(colorOffset + 3u));
  source.insertText("blue");
  EditorShellTestAccess::ClearRequestRenderAtEndOfFrame(shell);
  const std::uint64_t versionBefore =
      EditorShellTestAccess::App(shell).document().currentFrameVersion();

  window.beginFrame();
  ImGuiIO& io = ImGui::GetIO();
  if (!io.Fonts->IsBuilt()) {
    io.Fonts->Build();
  }
  EditorShellTestAccess::RenderSourcePane(shell, /*paneOriginY=*/0.0f, /*paneHeight=*/180.0f,
                                          /*paneWidth=*/260.0f, io.Fonts->Fonts[0]);
  window.endFrame();

  EXPECT_THAT(EditorShellTestAccess::App(shell).document().currentFrameVersion(),
              testing::Gt(versionBefore));
  const auto target =
      EditorShellTestAccess::App(shell).document().document().querySelector("#target");
  ASSERT_THAT(target, testing::Optional(testing::_));
  EXPECT_THAT(target->getComputedStyle().fill.get(),
              testing::Optional(svg::PaintServer(
                  svg::PaintServer::Solid(css::Color(css::RGBA(0, 0, 0xFF, 0xFF))))));
  EXPECT_THAT(EditorShellTestAccess::RequestRenderAtEndOfFrame(shell), testing::Eq(true));

  RunShellFrame(window, shell);
  ASSERT_TRUE(tests::WaitForNoRenderInFlight(shell.renderWorkerForReplay()));
  RunShellFrame(window, shell);
  EXPECT_THAT(EditorShellTestAccess::DisplayedDocVersion(shell),
              testing::Eq(EditorShellTestAccess::App(shell).document().currentFrameVersion()));
}

TEST(EditorShellTest, DrawsInheritedCssVariableAndPaintServerRopesInSourcePane) {
  constexpr std::string_view svg =
      R"SVG(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 80 80">
<defs><linearGradient id="spectrum"><stop stop-color="gold"/></linearGradient></defs>
<g style="--Ink: indigo">
  <rect id="tile" width="70" height="70"
        fill="url(#spectrum)" stroke="var(--Ink)"/>
</g>
</svg>)SVG";
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "Hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(svg, "reference-ropes.svg"));
  ASSERT_TRUE(shell.valid());
  auto& app = EditorShellTestAccess::App(shell);
  const auto tile = app.document().document().querySelector("#tile");
  ASSERT_THAT(tile, testing::Optional(testing::_));
  std::ignore = tile->getComputedStyle();
  EditorShellTestAccess::SetSourcePaneVisible(shell, true);
  EditorShellTestAccess::SetSourceFocusMode(shell, true);
  app.setSelection(*tile);
  EditorShellTestAccess::HighlightSelectionSourceIfNeeded(shell);
  window.beginFrame();
  auto& io = ImGui::GetIO();
  if (!io.Fonts->IsBuilt()) {
    io.Fonts->Build();
  }
  EditorShellTestAccess::RenderSourcePane(shell, 0.0f, 440.0f, 600.0f, io.Fonts->Fonts[0]);
  window.endFrame();
  const auto& ropes = EditorShellTestAccess::Source(shell).lastSourceRopeCost();
  EXPECT_EQ(ropes.candidateCount, 2);
  EXPECT_EQ(ropes.drawnCount, 2);
}

TEST(EditorShellTest, UseIsolationKeepsTheDefinitionAndBacklinkRopesInSourceFocus) {
  constexpr std::string_view source = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="200" height="100">
      <defs>
        <g id="shared"><rect id="inside" width="30" height="30"/></g>
      </defs>
      <use id="first" x="10" y="20" href="#shared"/>
      <use id="second" x="100" y="20" href="#shared"/>
    </svg>)svg";
  gui::EditorWindow window = MakeHiddenWindow();
  ASSERT_TRUE(window.valid());
  EditorShell shell(window, OptionsWithSource(source));
  auto& app = EditorShellTestAccess::App(shell);
  const auto first = app.document().document().querySelector("#first");
  ASSERT_THAT(first, testing::Ne(std::nullopt));
  ASSERT_TRUE(app.enterUseEdit(*first));
  EditorShellTestAccess::SetSourcePaneVisible(shell, true);
  EditorShellTestAccess::SetSourceFocusMode(shell, true);
  EditorShellTestAccess::HighlightSelectionSourceIfNeeded(shell);
  window.beginFrame();
  auto& io = ImGui::GetIO();
  if (!io.Fonts->IsBuilt()) {
    io.Fonts->Build();
  }
  EditorShellTestAccess::RenderSourcePane(shell, 0.0f, 440.0f, 600.0f, io.Fonts->Fonts[0]);
  window.endFrame();

  const auto& text = EditorShellTestAccess::Source(shell);
  EXPECT_TRUE(text.hasFocusPartition());
  EXPECT_GE(text.lastSourceRopeCost().candidateCount, 2);
  EXPECT_GE(text.lastSourceRopeCost().drawnCount, 2);
}

TEST(EditorShellTest, TypingStylesheetColorKeepsSourceFocusAndReferenceRopes) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "Hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kStyledSvg, "styled.svg"));
  ASSERT_THAT(shell.valid(), testing::Eq(true));

  TextEditor& source = EditorShellTestAccess::Source(shell);
  source.resetTextChanged();
  const std::size_t declarationOffset = source.getText().find("fill: red");
  ASSERT_THAT(declarationOffset, testing::Ne(std::string::npos));
  const std::size_t colorOffset = declarationOffset + 6u;
  source.setCursorPosition(source.getCoordinatesAtByteOffset(colorOffset));
  std::optional<StyleFocus> styleFocus =
      EditorShellTestAccess::StyleFocusAtSourceOffset(shell, colorOffset);
  ASSERT_THAT(styleFocus, testing::Optional(testing::_));
  ASSERT_THAT(styleFocus->partition.referenceLinks.empty(), testing::Eq(false));
  EditorShellTestAccess::ApplyStyleFocus(shell, std::move(*styleFocus));
  EditorShellTestAccess::SetSourceFocusMode(shell, true);
  ASSERT_THAT(source.hasFocusPartition(), testing::Eq(true));

  source.setSelection(source.getCoordinatesAtByteOffset(colorOffset),
                      source.getCoordinatesAtByteOffset(colorOffset + 3u));
  for (const char ch : std::string_view("blue")) {
    source.insertText(std::string(1, ch));
    window.beginFrame();
    ImGuiIO& io = ImGui::GetIO();
    if (!io.Fonts->IsBuilt()) {
      io.Fonts->Build();
    }
    EditorShellTestAccess::RenderSourcePane(shell, /*paneOriginY=*/0.0f,
                                            /*paneHeight=*/180.0f, /*paneWidth=*/260.0f,
                                            io.Fonts->Fonts[0]);
    window.endFrame();
    RunShellFrame(window, shell);
  }

  ASSERT_TRUE(tests::WaitForNoRenderInFlight(shell.renderWorkerForReplay()));
  RunShellFrame(window, shell);
  EXPECT_THAT(EditorShellTestAccess::DisplayedDocVersion(shell),
              testing::Eq(EditorShellTestAccess::App(shell).document().currentFrameVersion()));
  EXPECT_THAT(source.getText(), testing::HasSubstr("fill: blue"));
  EXPECT_THAT(std::string(EditorShellTestAccess::App(shell).document().document().source()),
              testing::HasSubstr("fill: blue"));
  const std::optional<svg::SVGElement> targetAfter =
      EditorShellTestAccess::App(shell).document().document().querySelector("#target");
  ASSERT_THAT(targetAfter, testing::Optional(testing::_));
  EXPECT_THAT(targetAfter->getComputedStyle().fill.get(),
              testing::Optional(svg::PaintServer(
                  svg::PaintServer::Solid(css::Color(css::RGBA(0, 0, 255, 255))))));
  EXPECT_THAT(source.hasFocusPartition(), testing::Eq(true));
  EXPECT_THAT(EditorShellTestAccess::SourceFocusOriginatedInStyle(shell), testing::Eq(true));
  EXPECT_THAT(source.isTextChanged(), testing::Eq(false));
  EXPECT_THAT(EditorShellTestAccess::App(shell).document().hasPendingMutations(),
              testing::Eq(false));
  const std::size_t cursorOffset = source.getByteOffsetAtCoordinates(source.getCursorPosition());
  EXPECT_THAT(cursorOffset,
              testing::AllOf(testing::Ge(colorOffset), testing::Le(colorOffset + 4u)));
  EXPECT_THAT(EditorShellTestAccess::StyleFocusAtSourceOffset(shell, cursorOffset),
              testing::Optional(testing::_));
  const std::optional<StyleFocus> focusAfter =
      EditorShellTestAccess::StyleFocusAtSourceCursor(shell);
  ASSERT_THAT(focusAfter, testing::Optional(testing::_));
  EXPECT_THAT(focusAfter->partition.referenceLinks.empty(), testing::Eq(false));
}

TEST(EditorShellTest, SelectedSplashStylesheetEditPresentsWithoutCanvasClick) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "Hidden editor window is unavailable on this host";
  }
  const EditorSample* splash = FindEditorSample("donner-splash");
  ASSERT_NE(splash, nullptr);
  std::string sourceText(splash->source);
  const std::size_t ruleOffset = sourceText.find(".cls-5 {");
  ASSERT_NE(ruleOffset, std::string::npos);
  const std::size_t originalColorOffset = sourceText.find("url(#linear-gradient)", ruleOffset);
  ASSERT_NE(originalColorOffset, std::string::npos);
  sourceText.replace(originalColorOffset, std::string_view("url(#linear-gradient)").size(), "red");

  EditorShell shell(window, OptionsWithSource(sourceText, "donner_splash.svg"));
  ASSERT_TRUE(shell.valid());
  EditorApp& app = EditorShellTestAccess::App(shell);
  const std::optional<svg::SVGElement> letter =
      app.document().document().querySelector("#Donner_D");
  ASSERT_THAT(letter, testing::Optional(testing::_));
  app.setSelection(*letter);

  TextEditor& source = EditorShellTestAccess::Source(shell);
  source.resetTextChanged();
  const std::size_t declarationOffset = source.getText().find("fill: red", ruleOffset);
  ASSERT_NE(declarationOffset, std::string::npos);
  const std::size_t colorOffset = declarationOffset + 6u;
  source.setCursorPosition(source.getCoordinatesAtByteOffset(colorOffset));
  std::optional<StyleFocus> styleFocus =
      EditorShellTestAccess::StyleFocusAtSourceOffset(shell, colorOffset);
  ASSERT_THAT(styleFocus, testing::Optional(testing::_));
  EditorShellTestAccess::ApplyStyleFocus(shell, std::move(*styleFocus));
  EditorShellTestAccess::SetSourceFocusMode(shell, true);
  source.setSelection(source.getCoordinatesAtByteOffset(colorOffset),
                      source.getCoordinatesAtByteOffset(colorOffset + 3u));
  source.insertText("green");
  const std::uint64_t before = app.document().currentFrameVersion();

  window.beginFrame();
  ImGuiIO& io = ImGui::GetIO();
  if (!io.Fonts->IsBuilt()) {
    io.Fonts->Build();
  }
  EditorShellTestAccess::RenderSourcePane(shell, /*paneOriginY=*/0.0f, /*paneHeight=*/180.0f,
                                          /*paneWidth=*/260.0f, io.Fonts->Fonts[0]);
  window.endFrame();
  EXPECT_GT(app.document().currentFrameVersion(), before);
  EXPECT_TRUE(EditorShellTestAccess::RequestRenderAtEndOfFrame(shell));

  for (const tests::HangGuard guard; guard.active();) {
    RunShellFrame(window, shell);
    if (EditorShellTestAccess::DisplayedDocVersion(shell) == app.document().currentFrameVersion()) {
      break;
    }
    ASSERT_TRUE(
        shell.renderWorkerForReplay().waitUntilNoRenderInFlightForTesting(guard.deadline()));
  }
  EXPECT_EQ(EditorShellTestAccess::DisplayedDocVersion(shell),
            app.document().currentFrameVersion());
  const std::optional<svg::SVGElement> updatedLetter =
      app.document().document().querySelector("#Donner_D");
  ASSERT_THAT(updatedLetter, testing::Optional(testing::_));
  EXPECT_THAT(updatedLetter->getComputedStyle().fill.get(),
              testing::Optional(svg::PaintServer(
                  svg::PaintServer::Solid(css::Color(css::RGBA(0, 128, 0, 255))))));
}

TEST(EditorShellTest, StyleFocusCursorAndPartitionGuards) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kStyledSvg, "styled.svg"));
  ASSERT_TRUE(shell.valid());

  const std::string sourceText = EditorShellTestAccess::Source(shell).getText();
  const std::size_t fillOffset = sourceText.find("fill");
  ASSERT_NE(fillOffset, std::string::npos);
  TextEditor& source = EditorShellTestAccess::Source(shell);
  source.setCursorPosition(source.getCoordinatesAtByteOffset(fillOffset));

  std::optional<StyleFocus> cursorFocus = EditorShellTestAccess::StyleFocusAtSourceCursor(shell);
  ASSERT_TRUE(cursorFocus.has_value());
  EXPECT_FALSE(cursorFocus->impactedElements.empty());

  EXPECT_FALSE(EditorShellTestAccess::StyleFocusAtSourceOffset(shell, 1).has_value());

  EditorShellTestAccess::SetSourceFocusMode(shell, false);
  EditorShellTestAccess::ApplySourcePartition(
      shell, FocusPartition{
                 .fullColor = {{.startLine = 1, .endLine = 2}},
                 .referenceColor = {{.startLine = 2, .endLine = 3}},
                 .dimmed = {{.startLine = 0, .endLine = 1}},
                 .hidden = {{.startLine = 3, .endLine = 4}},
             });
  EXPECT_TRUE(source.hasFocusPartition());

  source.insertText(" ");
  EXPECT_FALSE(EditorShellTestAccess::StyleFocusAtSourceCursor(shell).has_value());
}

TEST(EditorShellTest, RenderContextMenuOpenStoresPointAndHitElement) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  // INVARIANT: End the first shell before reusing its window and render device.
  {
    EditorShell shell(window, OptionsWithSource(kInitialSvg, "initial.svg"));
    ASSERT_TRUE(shell.valid());

    EditorShellTestAccess::OpenRenderPaneContextMenu(shell, Vector2d(12.0, 14.0));

    EXPECT_TRUE(EditorShellTestAccess::RenderContextMenuOpenRequested(shell));
    ASSERT_TRUE(EditorShellTestAccess::RenderContextMenuDocumentPoint(shell).has_value());
    EXPECT_EQ(*EditorShellTestAccess::RenderContextMenuDocumentPoint(shell), Vector2d(12.0, 14.0));
    EXPECT_TRUE(EditorShellTestAccess::RenderContextMenuHasHitElement(shell));
  }

  EditorShell invalidShell(window, OptionsWithSource("<svg><rect></svg>", "broken.svg"));
  ASSERT_TRUE(invalidShell.valid());
  EditorShellTestAccess::OpenRenderPaneContextMenu(invalidShell, Vector2d(1.0, 1.0));
  EXPECT_TRUE(EditorShellTestAccess::RenderContextMenuOpenRequested(invalidShell));
  EXPECT_FALSE(EditorShellTestAccess::RenderContextMenuHasHitElement(invalidShell));
}

TEST(EditorShellTest, TouchLayoutDoublesTheContextMenuStrokeTolerance) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(R"svg(
<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
  <line x1="10" y1="50" x2="90" y2="50" stroke="black" stroke-width="1"/>
</svg>)svg"));
  ASSERT_TRUE(shell.valid());
  RunIdleFramesToQuiescence(window, shell, 6);
  ASSERT_TRUE(EditorShellTestAccess::AdaptiveUiLayout(shell).compactTouch());

  const double pixel = 1.0 / shell.viewportForReadback().pixelsPerDocUnit();
  EditorShellTestAccess::OpenRenderPaneContextMenu(shell, Vector2d(50, 50.5 + 3.8 * pixel));
  EXPECT_TRUE(EditorShellTestAccess::RenderContextMenuHasHitElement(shell));
  EditorShellTestAccess::OpenRenderPaneContextMenu(shell, Vector2d(50, 50.5 + 4.2 * pixel));
  EXPECT_FALSE(EditorShellTestAccess::RenderContextMenuHasHitElement(shell));
}

TEST(EditorShellTest, RenderContextMenuRendersHitEmptyAndNoDocumentStates) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  {
    EditorShell shell(window, OptionsWithSource(kInitialSvg, "initial.svg"));
    ASSERT_TRUE(shell.valid());
    EditorShellTestAccess::OpenRenderPaneContextMenu(shell, Vector2d(12.0, 14.0));
    RenderContextMenuFrame(window, shell);
    EXPECT_FALSE(EditorShellTestAccess::RenderContextMenuOpenRequested(shell));
    EXPECT_TRUE(EditorShellTestAccess::RenderContextMenuHasHitElement(shell));

    EditorShellTestAccess::OpenRenderPaneContextMenu(shell, Vector2d(400.0, 300.0));
    RenderContextMenuFrame(window, shell);
    EXPECT_FALSE(EditorShellTestAccess::RenderContextMenuOpenRequested(shell));
    EXPECT_FALSE(EditorShellTestAccess::RenderContextMenuHasHitElement(shell));
  }

  EditorShell invalidShell(window, OptionsWithSource("<svg><rect></svg>", "broken.svg"));
  ASSERT_TRUE(invalidShell.valid());
  EditorShellTestAccess::OpenRenderPaneContextMenu(invalidShell, Vector2d(1.0, 1.0));
  RenderContextMenuFrame(window, invalidShell);
  EXPECT_FALSE(EditorShellTestAccess::RenderContextMenuOpenRequested(invalidShell));
  EXPECT_FALSE(EditorShellTestAccess::RenderContextMenuHasHitElement(invalidShell));
}

TEST(EditorShellTest, DocumentSpaceReplayInputSelectsHitElementAndHandlesGuards) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  {
    EditorShell invalidShell(window, OptionsWithSource("<svg><rect></svg>", "broken.svg"));
    ASSERT_TRUE(invalidShell.valid());
    invalidShell.queueDocumentSpaceReplayInputForTesting(EditorShellDocumentReplayInput{
        .documentPoint = Vector2d(12.0, 14.0),
        .hitElementId = std::string("target"),
    });
    EditorShellTestAccess::ApplyPendingDocumentSpaceReplayInput(invalidShell);
    EXPECT_TRUE(EditorShellTestAccess::App(invalidShell).selectedElements().empty());
  }

  EditorShell shell(window, OptionsWithSource(kInitialSvg, "initial.svg"));
  ASSERT_TRUE(shell.valid());

  EditorShellTestAccess::ApplyPendingDocumentSpaceReplayInput(shell);
  EXPECT_TRUE(EditorShellTestAccess::App(shell).selectedElements().empty());

  shell.queueDocumentSpaceReplayInputForTesting(EditorShellDocumentReplayInput{
      .documentPoint = Vector2d(12.0, 14.0),
      .hitElementId = std::string("target"),
  });
  EditorShellTestAccess::ApplyPendingDocumentSpaceReplayInput(shell);
  ASSERT_TRUE(EditorShellTestAccess::App(shell).selectedElement().has_value());
  EXPECT_EQ(EditorShellTestAccess::App(shell).selectedElement()->id(), "target");

  shell.queueDocumentSpaceReplayInputForTesting(EditorShellDocumentReplayInput{
      .documentPoint = Vector2d(12.0, 14.0),
      .hitElementId = std::string("target"),
  });
  EditorShellTestAccess::ApplyPendingDocumentSpaceReplayInput(shell);
  ASSERT_TRUE(EditorShellTestAccess::App(shell).selectedElement().has_value());
  EXPECT_EQ(EditorShellTestAccess::App(shell).selectedElement()->id(), "target");

  shell.queueDocumentSpaceReplayInputForTesting(EditorShellDocumentReplayInput{
      .documentPoint = Vector2d(20.0, 30.0),
      .hitElementId = std::string(),
  });
  EditorShellTestAccess::ApplyPendingDocumentSpaceReplayInput(shell);
  ASSERT_TRUE(EditorShellTestAccess::App(shell).selectedElement().has_value());
  EXPECT_EQ(EditorShellTestAccess::App(shell).selectedElement()->id(), "target");
}

TEST(EditorShellTest, DocumentSpaceReplayInputRoutesSelectPressAndRelease) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kInitialSvg, "initial.svg"));
  ASSERT_TRUE(shell.valid());
  EditorShellTestAccess::ConfigureViewport(shell, Box2d::FromXYWH(0.0, 0.0, 120.0, 80.0));
  EditorShellTestAccess::ClearRequestRenderAtEndOfFrame(shell);

  shell.queueDocumentSpaceReplayInputForTesting(EditorShellDocumentReplayInput{
      .documentPoint = Vector2d(12.0, 14.0),
      .leftMouseDown = true,
      .leftMousePressed = true,
      .hitElementId = std::string("target"),
  });
  EditorShellTestAccess::ApplyPendingDocumentSpaceReplayInput(shell);

  ASSERT_TRUE(EditorShellTestAccess::App(shell).selectedElement().has_value());
  EXPECT_EQ(EditorShellTestAccess::App(shell).selectedElement()->id(), "target");
  EXPECT_TRUE(EditorShellTestAccess::RequestRenderAtEndOfFrame(shell));

  EditorShellTestAccess::ClearRequestRenderAtEndOfFrame(shell);
  shell.queueDocumentSpaceReplayInputForTesting(EditorShellDocumentReplayInput{
      .documentPoint = Vector2d(24.0, 22.0),
      .leftMouseDown = true,
      .hitElementId = std::string("target"),
  });
  EditorShellTestAccess::ApplyPendingDocumentSpaceReplayInput(shell);

  ASSERT_TRUE(EditorShellTestAccess::App(shell).selectedElement().has_value());
  EXPECT_EQ(EditorShellTestAccess::App(shell).selectedElement()->id(), "target");
  EXPECT_TRUE(EditorShellTestAccess::RequestRenderAtEndOfFrame(shell));

  EditorShellTestAccess::ClearRequestRenderAtEndOfFrame(shell);
  shell.queueDocumentSpaceReplayInputForTesting(EditorShellDocumentReplayInput{
      .documentPoint = Vector2d(12.0, 14.0),
      .leftMouseReleased = true,
      .hitElementId = std::string("target"),
  });
  EditorShellTestAccess::ApplyPendingDocumentSpaceReplayInput(shell);

  ASSERT_TRUE(EditorShellTestAccess::App(shell).selectedElement().has_value());
  EXPECT_EQ(EditorShellTestAccess::App(shell).selectedElement()->id(), "target");
  EXPECT_TRUE(EditorShellTestAccess::RequestRenderAtEndOfFrame(shell));
}

void RunFullDesktopFrameLoopPresentsShapeDragBeforeMouseUp(double contentScale) {
  gui::EditorWindow window(TestWindowOptions(
      {
          .title = "Donner full desktop drag regression",
          .initialWidth = 1200,
          .initialHeight = 800,
      },
      contentScale));
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }
  ExpectTestWindowScale(window, Vector2i(1200, 800), contentScale);

  EditorShell shell(window, OptionsWithSource(kInitialSvg, "initial.svg"));
  ASSERT_TRUE(shell.valid());
  std::optional<svg::SVGElement> target =
      EditorShellTestAccess::App(shell).document().document().querySelector("#target");
  ASSERT_THAT(target, ::testing::Optional(::testing::_));
  // INVARIANT: Prime the selected-layer cache before measuring pointer rebasing. The test
  // must isolate presentation of promoted pixels from worker capture timing.
  EditorShellTestAccess::App(shell).setSelection(*target);
  const auto runFrameWithMouse = [&](const ImVec2& mouse, bool mouseDown) {
    ImGuiIO& io = ImGui::GetIO();
    io.AddMousePosEvent(mouse.x, mouse.y);
    io.AddMouseButtonEvent(0, mouseDown);
    window.beginFrame();
    shell.runFrame();
    window.endFrame();
  };
  const tests::HangGuard prewarmGuard;
  for (int frame = 0; prewarmGuard.active(); ++frame) {
    runFrameWithMouse(ImVec2(-20.0f, -20.0f), /*mouseDown=*/false);
    if (!EditorShellTestAccess::RendererBusy(shell) && frame >= 2) {
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  ASSERT_THAT(shell.layerInspectorStatusForReadback().displayedDragPreview,
              ::testing::Optional(::testing::_))
      << "The drag assertion requires a promoted selected-layer cache";

  const auto screenPoint = [&](const Vector2d& documentPoint) {
    const Vector2d screen = shell.viewportForReadback().documentToScreen(documentPoint);
    return ImVec2(static_cast<float>(screen.x), static_cast<float>(screen.y));
  };
  runFrameWithMouse(screenPoint(Vector2d(20.0, 20.0)), /*mouseDown=*/false);
  runFrameWithMouse(screenPoint(Vector2d(20.0, 20.0)), /*mouseDown=*/true);
  runFrameWithMouse(screenPoint(Vector2d(25.0, 23.0)), /*mouseDown=*/true);
  runFrameWithMouse(screenPoint(Vector2d(35.0, 28.0)), /*mouseDown=*/true);

  ASSERT_TRUE(EditorShellTestAccess::App(shell).selectedElement().has_value())
      << "pendingClick=" << EditorShellTestAccess::HasPendingClick(shell)
      << " rendererBusy=" << EditorShellTestAccess::RendererBusy(shell);
  ASSERT_EQ(EditorShellTestAccess::App(shell).selectedElement()->id(), "target");
  EXPECT_THAT(EditorShellTestAccess::SelectionChromePathCount(shell), ::testing::Gt(0u))
      << "The held drag must present the selected path alongside its bounds.";
  const LayerInspectorStatusReadback status = shell.layerInspectorStatusForReadback();
  ASSERT_TRUE(status.activeDragPreview.has_value())
      << "The full desktop frame loop must retain a live drag preview";
  EXPECT_EQ(status.activeDragPreview->translation, Vector2d(15.0, 8.0));
  ASSERT_TRUE(status.displayedDragPreview.has_value())
      << "A promoted drag tile must retain the worker epoch its pixels represent";
  constexpr Vector2d kTargetProbePoint(10.0, 12.0);
  const Vector2d expectedLiveProbe =
      status.activeDragPreview->documentFromCachedDocument.transformPosition(kTargetProbePoint);
  const bool hasLiveDragTile =
      std::ranges::any_of(status.tiles, [&](const LayerInspectorStatusReadback::Tile& tile) {
        if (!tile.isDragTarget) {
          return false;
        }
        const Vector2d presentedProbe =
            tile.presentedDocumentFromCachedDocument.transformPosition(kTargetProbePoint);
        return std::abs(presentedProbe.x - expectedLiveProbe.x) < 1e-6 &&
               std::abs(presentedProbe.y - expectedLiveProbe.y) < 1e-6;
      });
  std::ostringstream tileDiagnostics;
  for (const LayerInspectorStatusReadback::Tile& tile : status.tiles) {
    tileDiagnostics << "\n  id=" << tile.id << " dragTarget=" << tile.isDragTarget
                    << " cachedTranslation=(" << tile.documentFromCachedDocument.data[4] << ", "
                    << tile.documentFromCachedDocument.data[5] << ") presentedTranslation=("
                    << tile.presentedDocumentFromCachedDocument.data[4] << ", "
                    << tile.presentedDocumentFromCachedDocument.data[5] << ")";
  }
  EXPECT_TRUE(hasLiveDragTile)
      << "At least one cached shape tile must rebase its represented worker epoch onto the live "
         "drag transform before mouse-up; tiles:"
      << tileDiagnostics.str();

  runFrameWithMouse(screenPoint(Vector2d(35.0, 28.0)), /*mouseDown=*/false);
}

TEST(EditorShellTest, FullDesktopFrameLoopPresentsShapeDragBeforeMouseUp) {
  RunFullDesktopFrameLoopPresentsShapeDragBeforeMouseUp(kTestContentScale);
}

// INVARIANT: Keep a 1x smoke cross-section so the forced 2x suite cannot hide 1x startup,
// held-drag presentation, and pane or overlay failures.
TEST(EditorShell1xSmokeTest, HiddenWindowShellConstructsAndRunsFrames) {
  RunHiddenWindowShellConstructsAndRunsFrames(/*contentScale=*/1.0);
}

TEST(EditorShell1xSmokeTest, FullDesktopFrameLoopPresentsShapeDragBeforeMouseUp) {
  RunFullDesktopFrameLoopPresentsShapeDragBeforeMouseUp(/*contentScale=*/1.0);
}

TEST(EditorShell1xSmokeTest, FullFrameSmokeCoversPanelSourceAndContextMenuStates) {
  RunFullFrameSmokeCoversPanelSourceAndContextMenuStates(/*contentScale=*/1.0);
}

namespace {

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
  if (rect.width() <= 0.0 || rect.height() <= 0.0 || pixels.x <= 0 || pixels.y <= 0 ||
      visible.width() <= 0.0 || visible.height() <= 0.0 || !rect.contains(visible.topLeft) ||
      !rect.contains(visible.bottomRight)) {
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

svg::RendererBitmap DrawRetinaDragFrame(gui::EditorWindow& window, EditorShell& shell,
                                        const Vector2d& documentPoint, bool mouseDown,
                                        bool capture) {
  const Vector2d screen = shell.viewportForReadback().documentToScreen(documentPoint);
  ImGuiIO& io = ImGui::GetIO();
  io.AddMousePosEvent(static_cast<float>(screen.x), static_cast<float>(screen.y));
  io.AddMouseButtonEvent(0, mouseDown);
  if (capture) {
    shell.setContentOnlyCaptureForNextFrameForReplay(true);
  }
  window.beginFrame();
  shell.runFrame();
  if (capture) {
    return window.endFrameAndReadPixels();
  }
  window.endFrame();
  return svg::RendererBitmap{};
}

svg::RendererBitmap RunRetinaDragFrame(gui::EditorWindow& window, EditorShell& shell,
                                       const Vector2d& documentPoint, bool mouseDown,
                                       bool capture) {
  svg::RendererBitmap bitmap =
      DrawRetinaDragFrame(window, shell, documentPoint, mouseDown, capture);
  if (capture && bitmap.empty() &&
      WaitForPresentationSlot(window) == gui::EditorWindow::PresentationProgress::Ready) {
    // INVARIANT: A frame that ended before capture cannot acknowledge readiness. Admit a new frame.
    return DrawRetinaDragFrame(window, shell, documentPoint, mouseDown, true);
  }
  return bitmap;
}

void DeferRetinaCapture(gui::EditorWindow& window, EditorShell& shell,
                        const Vector2d& documentPoint, std::uint64_t& completionProbes) {
  window.setPresentationCompletionProbeForTesting([] { return std::uint64_t{0}; });
  for (int frame = 0; frame < 3; ++frame) {
    (void)RunRetinaDragFrame(window, shell, documentPoint, false, false);
  }
  window.setPresentationCompletionProbeForTesting([&completionProbes] {
    return ++completionProbes < 3 ? std::uint64_t{0} : std::numeric_limits<std::uint64_t>::max();
  });
}

void RunGeodeColdDirectRetinaDrag(std::string_view id, bool selectFromLayers,
                                  bool waitForSelectedPrewarm = false,
                                  bool deferInitialCapture = false) {
  std::uint64_t completionProbes = 0;
  gui::EditorWindow window(TestWindowOptions({
      .title = "Geode direct Retina pointer drag",
      .initialWidth = 1600,
      .initialHeight = 900,
      .forceOffscreenRenderTarget = true,
      .enableFramebufferReadback = true,
  }));
  if (!window.valid()) {
    GTEST_SKIP() << "Retina framebuffer readback is unavailable on this host";
  }
  const EditorSample* splash = FindEditorSample("geode-splash");
  ASSERT_NE(splash, nullptr);
  EditorShell shell(window, OptionsWithSource(splash->source, "geode_splash.svg"));
  ASSERT_TRUE(shell.valid());
  DriveGlobalShortcut(shell, {ImGuiKey_A});
  ASSERT_NEAR(window.displayScale(), 2.0, 1e-6);
  EditorApp& app = EditorShellTestAccess::App(shell);
  const auto frame = [&](const Vector2d& documentPoint, bool mouseDown, bool capture) {
    return RunRetinaDragFrame(window, shell, documentPoint, mouseDown, capture);
  };
  for (const tests::HangGuard coldGuard; coldGuard.active();) {
    (void)frame(Vector2d(-100.0, -100.0), false, false);
    if (!shell.renderWorkerForReplay().waitUntilNoRenderInFlightForTesting(coldGuard.deadline())) {
      break;
    }
    if (EditorShellTestAccess::DisplayedDocVersion(shell) == app.document().currentFrameVersion()) {
      break;
    }
  }
  ASSERT_EQ(EditorShellTestAccess::DisplayedDocVersion(shell),
            app.document().currentFrameVersion());
  (void)frame(Vector2d(-100.0, -100.0), false, false);
  (void)frame(Vector2d(-100.0, -100.0), false, false);

  const auto target = app.document().document().querySelector("#" + std::string(id));
  ASSERT_TRUE(target.has_value());
  const Entity targetEntity = target->entity();
  const auto bounds = target->cast<svg::SVGGeometryElement>().worldBounds();
  ASSERT_TRUE(bounds.has_value());
  std::optional<Vector2d> hitPoint;
  const Vector2d center = (bounds->topLeft + bounds->bottomRight) / 2.0;
  if (selectFromLayers) {
    // INVARIANT: Select from Layers because later-painted facets cover the silhouette; a canvas
    // click would select a different shape before the held-drag test starts.
    hitPoint = center;
  } else {
    double bestDistance = std::numeric_limits<double>::infinity();
    for (int y = 1; y < 17; ++y) {
      for (int x = 1; x < 17; ++x) {
        const Vector2d point =
            bounds->topLeft + Vector2d(bounds->width() * x / 17.0, bounds->height() * y / 17.0);
        const auto hit = app.hitTest(point);
        const double distance = (point - center).lengthSquared();
        if (hit.has_value() && hit->id() == id && distance < bestDistance) {
          hitPoint = point;
          bestDistance = distance;
        }
      }
    }
  }
  ASSERT_TRUE(hitPoint.has_value()) << id << " has no canvas hit point";
  const ViewportState viewport = shell.viewportForReadback();
  const Box2d crop = Box2d::FromXYWH(bounds->topLeft.x - 8.0, bounds->topLeft.y - 8.0,
                                     bounds->width() + 90.0, bounds->height() + 16.0);
  if (deferInitialCapture) {
    DeferRetinaCapture(window, shell, *hitPoint, completionProbes);
  }
  const svg::RendererBitmap before = frame(*hitPoint, false, true);
  window.setPresentationCompletionProbeForTesting({});
  ASSERT_GE(before.dimensions.x, 3000);
  ASSERT_GE(before.dimensions.y, 1600);
  const svg::RendererBitmap beforeCrop =
      CropDocumentRect(before, viewport, window.displayScale(), crop);
  ASSERT_FALSE(beforeCrop.empty());
  if (selectFromLayers) {
    shell.renderWorkerForReplay().setReplayRenderDelayForTesting(std::chrono::milliseconds(45));
    app.setSelection(*target);
    EditorShellTestAccess::SetRequestRenderAtEndOfFrame(shell);
    (void)frame(*hitPoint, false, false);
    if (waitForSelectedPrewarm) {
      const auto awaitSelectedPrewarm = [&] {
        for (const tests::HangGuard settledGuard; settledGuard.active();) {
          (void)frame(*hitPoint, false, false);
          if (!shell.renderWorkerForReplay().waitUntilNoRenderInFlightForTesting(
                  settledGuard.deadline())) {
            break;
          }
          if (!EditorShellTestAccess::RendererBusy(shell) &&
              EditorShellTestAccess::DisplayedDocVersion(shell) ==
                  app.document().currentFrameVersion()) {
            return true;
          }
        }
        return false;
      };
      ASSERT_TRUE(awaitSelectedPrewarm())
          << "The selected silhouette prewarm did not settle before mouse-down";
      ASSERT_FALSE(EditorShellTestAccess::RendererBusy(shell))
          << "The selected silhouette prewarm did not settle before mouse-down";
      ASSERT_GT(EditorShellTestAccess::DisplayedSelectionBoundsCount(shell), 0u);
      const auto coveringHit = app.hitTest(*hitPoint);
      ASSERT_TRUE(coveringHit.has_value());
      ASSERT_NE(coveringHit->id(), id);
      (void)frame(*hitPoint, true, false);
      (void)frame(*hitPoint, false, false);
      ASSERT_TRUE(app.selectedElement().has_value());
      EXPECT_EQ(app.selectedElement()->id(), coveringHit->id())
          << "A click without dragging must select the topmost covering facet";

      app.setSelection(*target);
      EditorShellTestAccess::SetRequestRenderAtEndOfFrame(shell);
      (void)frame(*hitPoint, false, false);
      ASSERT_TRUE(awaitSelectedPrewarm());

      // INVARIANT: Release the selection click before starting the independent drag gesture.
      window.beginFrameWithInput({
          .deltaSeconds = ImGui::GetIO().MouseDoubleClickTime + 1.0 / 60.0,
          .mousePosition = shell.viewportForReadback().documentToScreen(*hitPoint),
      });
      shell.runFrame();
      window.endFrame();
    }
  }
  const std::uint64_t displayedBefore = EditorShellTestAccess::DisplayedDocVersion(shell);
  (void)frame(*hitPoint, true, false);
  ASSERT_THAT(ImGui::GetIO().MouseClickedCount[0], ::testing::Eq(1))
      << "The drag must start as a separate single-click gesture";

  tests::BitmapGoldenCompareParams signalParams = tests::PixelmatchIdentityParams();
  signalParams.maxMismatchedPixels = std::numeric_limits<int>::max();
  bool activeDrag = false;
  bool wrongActiveDragEntity = false;
  int requestsPosted = 0;
  constexpr double kFirstHeldDx = 12.0;
  // INVARIANT: Move before the stationary X-ray hold opens, and keep both probe points inside
  // the clip so they remain visibly distinct.
  constexpr double kInitialMovementScreenPx = 3.0;
  ASSERT_GT(viewport.pixelsPerDocUnit(), 0.0);
  const double firstMovementDx = kInitialMovementScreenPx / viewport.pixelsPerDocUnit();
  ASSERT_LT(firstMovementDx, kFirstHeldDx)
      << "logical pixels per document unit: " << viewport.pixelsPerDocUnit();
  for (int move = 1; move <= 24; ++move) {
    const double dx =
        firstMovementDx + (kFirstHeldDx - firstMovementDx) * static_cast<double>(move - 1) / 23.0;
    (void)frame(*hitPoint + Vector2d(dx, 0.0), true, false);
    const LayerInspectorStatusReadback status = shell.layerInspectorStatusForReadback();
    if (status.activeDragPreview.has_value()) {
      activeDrag = true;
      wrongActiveDragEntity |= status.activeDragPreview->entity != targetEntity;
    }
    requestsPosted += EditorShellTestAccess::RenderRequestsPosted(shell);
    std::this_thread::sleep_for(std::chrono::milliseconds(3));
  }
  std::ostringstream heldDiagnostics;
  std::optional<svg::RendererBitmap> lastHeldFrame;
  std::optional<svg::RendererBitmap> lastHeldCrop;
  const auto awaitHeldPixels = [&](double dx, std::uint64_t minimumVersion,
                                   const svg::RendererBitmap& prior,
                                   std::string_view phase) -> std::optional<svg::RendererBitmap> {
    const Vector2d pointer = *hitPoint + Vector2d(dx, 0.0);
    const tests::HangGuard guard;
    for (int tick = 0; guard.active(); ++tick) {
      (void)frame(pointer, true, false);
      requestsPosted += EditorShellTestAccess::RenderRequestsPosted(shell);
      const LayerInspectorStatusReadback status = shell.layerInspectorStatusForReadback();
      if (status.activeDragPreview.has_value()) {
        activeDrag = true;
        wrongActiveDragEntity |= status.activeDragPreview->entity != targetEntity;
      }
      const std::uint64_t currentVersion = app.document().currentFrameVersion();
      const bool pendingTransform = app.document().hasPendingMutations();
      const bool rendererBusy = EditorShellTestAccess::RendererBusy(shell);
      if (currentVersion <= minimumVersion || status.displayedDocVersion < currentVersion ||
          pendingTransform) {
        heldDiagnostics << "\n  phase=" << phase << " wait=" << tick
                        << " current=" << currentVersion
                        << " displayed=" << status.displayedDocVersion
                        << " pendingTransform=" << pendingTransform
                        << " rendererBusy=" << rendererBusy;
        (void)shell.renderWorkerForReplay().waitUntilNoRenderInFlightForTesting(guard.deadline());
        continue;
      }
      svg::RendererBitmap held = frame(pointer, true, true);
      requestsPosted += EditorShellTestAccess::RenderRequestsPosted(shell);
      const LayerInspectorStatusReadback capturedStatus = shell.layerInspectorStatusForReadback();
      const svg::RendererBitmap heldCrop =
          CropDocumentRect(held, viewport, window.displayScale(), crop);
      EXPECT_EQ(heldCrop.dimensions, prior.dimensions)
          << "The same fixed document crop changed size during a held drag";
      int baselinePixels = -1;
      int successivePixels = -1;
      if (!heldCrop.empty()) {
        const std::string label =
            std::string(id) + "_" + std::string(phase) + "_" + std::to_string(tick);
        tests::CompareBitmapToBitmap(heldCrop, beforeCrop, label + "_baseline", signalParams,
                                     &baselinePixels);
        tests::CompareBitmapToBitmap(heldCrop, prior, label + "_successive", signalParams,
                                     &successivePixels);
      }
      heldDiagnostics << "\n  phase=" << phase << " capture=" << tick
                      << " current=" << app.document().currentFrameVersion()
                      << " displayed=" << capturedStatus.displayedDocVersion << " translationX="
                      << (capturedStatus.activeDragPreview.has_value()
                              ? capturedStatus.activeDragPreview->translation.x
                              : std::numeric_limits<double>::quiet_NaN())
                      << " baselinePixels=" << baselinePixels
                      << " successivePixels=" << successivePixels << " displayedPreviewX="
                      << (capturedStatus.displayedDragPreview.has_value()
                              ? capturedStatus.displayedDragPreview->translation.x
                              : std::numeric_limits<double>::quiet_NaN())
                      << " activeTileDraws="
                      << capturedStatus.frameCost.directPresentation.activeTileDrawCount
                      << " tiles=" << capturedStatus.tiles.size() << " pendingSelectedRaster="
                      << (capturedStatus.pendingSelectedLayerRasterizationEntity != entt::null)
                      << " pendingSelectedVersion="
                      << capturedStatus.pendingSelectedLayerRasterizationVersion;
      for (const LayerInspectorStatusReadback::Tile& tile : capturedStatus.tiles) {
        if (tile.isDragTarget) {
          heldDiagnostics << " targetTile=" << tile.id << ":" << tile.generation
                          << " presentedX=" << tile.presentedDragTranslationDoc.x
                          << " payload=" << tile.bitmapDimsPx.x << "x" << tile.bitmapDimsPx.y
                          << " metadataOnly=" << tile.metadataOnly;
        }
      }
      int loggedOwnerTiles = 0;
      for (const LayerInspectorStatusReadback::Tile& tile : capturedStatus.tiles) {
        if (tile.kind == RenderResult::CompositedTile::Kind::Layer && loggedOwnerTiles < 12) {
          heldDiagnostics << " ownerTile=" << tile.id << ":" << tile.generation
                          << " presentedX=" << tile.presentedDragTranslationDoc.x
                          << " payload=" << tile.bitmapDimsPx.x << "x" << tile.bitmapDimsPx.y;
          ++loggedOwnerTiles;
        }
      }
      lastHeldFrame = std::move(held);
      lastHeldCrop = heldCrop;
      if (successivePixels > 0 && capturedStatus.activeDragPreview.has_value() &&
          capturedStatus.activeDragPreview->entity == targetEntity &&
          std::abs(capturedStatus.activeDragPreview->translation.x - dx) < 0.5) {
        return heldCrop;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return std::nullopt;
  };
  // INVARIANT: Keep translations within the unmoved crystal clip. Outside it, two correctly
  // drawn frames can both be empty and make the pixel comparison meaningless.
  const auto firstHeld = awaitHeldPixels(kFirstHeldDx, displayedBefore, beforeCrop, "first_held");
  if (!firstHeld.has_value() && lastHeldFrame.has_value() && lastHeldCrop.has_value()) {
    if (const char* outputDir = std::getenv("TEST_UNDECLARED_OUTPUTS_DIR")) {
      const std::array<std::pair<const char*, const svg::RendererBitmap*>, 4> frames = {
          std::pair{"before_full", &before}, std::pair{"last_held_full", &*lastHeldFrame},
          std::pair{"before_crop", &beforeCrop}, std::pair{"last_held_crop", &*lastHeldCrop}};
      for (const auto& [stage, bitmap] : frames) {
        const std::filesystem::path path =
            std::filesystem::path(outputDir) / (std::string(id) + "_" + stage + ".png");
        (void)svg::RendererImageIO::writeRgbaPixelsToPngFile(
            path.string().c_str(), bitmap->pixels, bitmap->dimensions.x, bitmap->dimensions.y,
            bitmap->rowBytes / 4u);
      }
    }
  }
  ASSERT_TRUE(firstHeld.has_value())
      << "The first held position never reached the canvas before mouse-up; posted="
      << requestsPosted << " busy=" << EditorShellTestAccess::RendererBusy(shell)
      << " logicalPixelsPerDocUnit=" << viewport.pixelsPerDocUnit()
      << " firstMovementDx=" << firstMovementDx
      << " cropFrameOrigin=" << viewport.documentToScreen(crop.topLeft) * window.displayScale()
      << " cropDims=" << beforeCrop.dimensions.x << "x" << beforeCrop.dimensions.y
      << " framebufferDims=" << before.dimensions.x << "x" << before.dimensions.y
      << heldDiagnostics.str();
  const std::uint64_t firstVersion = app.document().currentFrameVersion();
  (void)frame(*hitPoint + Vector2d(20.0, 0.0), true, false);
  requestsPosted += EditorShellTestAccess::RenderRequestsPosted(shell);
  const auto secondHeld = awaitHeldPixels(20.0, firstVersion, *firstHeld, "second_held");
  ASSERT_TRUE(secondHeld.has_value())
      << "The second held position never produced distinct canvas pixels before mouse-up; "
      << "posted=" << requestsPosted << " busy=" << EditorShellTestAccess::RendererBusy(shell)
      << heldDiagnostics.str();
  ASSERT_TRUE(app.selectedElement().has_value());
  EXPECT_EQ(app.selectedElement()->id(), id)
      << "chosen hitPoint=" << *hitPoint << " center=" << center << " viewportAfter="
      << shell.viewportForReadback().screenToDocument(viewport.documentToScreen(*hitPoint));
  EXPECT_TRUE(activeDrag) << "A direct canvas press did not begin the selected shape drag";
  EXPECT_FALSE(wrongActiveDragEntity) << "The held native gesture dragged another Geode element";
  EXPECT_GT(requestsPosted, 0) << "No raster request was posted during the held gesture";
  (void)frame(*hitPoint + Vector2d(20.0, 0.0), false, false);
}

TEST(EditorShellTest, GeodeCrownColdDirectRetinaDragPresentsBeforeMouseUp) {
  RunGeodeColdDirectRetinaDrag("central-crown-face-2", /*selectFromLayers=*/false);
}

TEST(EditorShellTest, GeodeSilhouetteColdDirectRetinaDragPresentsBeforeMouseUp) {
  RunGeodeColdDirectRetinaDrag("central-silhouette", /*selectFromLayers=*/true);
}

TEST(EditorShellTest, GeodeSilhouetteRetinaCaptureWaitsForPresentationAdmission) {
  RunGeodeColdDirectRetinaDrag("central-silhouette", /*selectFromLayers=*/true,
                               /*waitForSelectedPrewarm=*/false, /*deferInitialCapture=*/true);
}

TEST(EditorShellTest, GeodeSilhouetteSettledLayersSelectionStillDragsSelectedShape) {
  RunGeodeColdDirectRetinaDrag("central-silhouette", /*selectFromLayers=*/true,
                               /*waitForSelectedPrewarm=*/true);
}

TEST(EditorShellTest, DragMutationWaitsForQueuedRenderToConsumeItsDocument) {
  gui::EditorWindow window = MakeHiddenWindow();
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
  gui::EditorWindow window = MakeHiddenWindow();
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
  gui::EditorWindow window = MakeHiddenWindow();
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
  gui::EditorWindow window = MakeHiddenWindow();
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
  gui::EditorWindow window = MakeHiddenWindow();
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
  gui::EditorWindow window = MakeHiddenWindow();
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
  gui::EditorWindow window = MakeHiddenWindow();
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
  gui::EditorWindow window = MakeHiddenWindow();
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
  gui::EditorWindow window = MakeHiddenWindow();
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
  gui::EditorWindow window = MakeHiddenWindow();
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
  gui::EditorWindow window = MakeHiddenWindow();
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
  gui::EditorWindow window = MakeHiddenWindow();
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
  gui::EditorWindow window = MakeHiddenWindow();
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
  gui::EditorWindow window = MakeHiddenWindow();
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
  gui::EditorWindow window = MakeHiddenWindow();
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
  gui::EditorWindow window = MakeHiddenWindow();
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
  gui::EditorWindow window = MakeHiddenWindow();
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
  gui::EditorWindow window = MakeHiddenWindow();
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
  gui::EditorWindow window = MakeHiddenWindow();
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
  gui::EditorWindow window = MakeHiddenWindow();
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
  gui::EditorWindow window = MakeHiddenWindow();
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
  gui::EditorWindow window = MakeHiddenWindow();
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
  gui::EditorWindow window = MakeHiddenWindow();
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
  gui::EditorWindow window = MakeHiddenWindow();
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

TEST(EditorShellTest, ActiveDragDefersSidebarRefreshWakesUntilRelease) {
  gui::EditorWindow window = MakeHiddenWindow();
  ASSERT_TRUE(window.valid());
  EditorShell shell(window, OptionsWithSource(
                                R"(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64">
        <rect id="box" x="8" y="8" width="24" height="24" fill="red"/>
      </svg>)"));
  ASSERT_TRUE(shell.valid());
  ASSERT_FALSE(EditorShellTestAccess::RendererBusy(shell));

  auto rect = EditorShellTestAccess::App(shell).document().document().querySelector("#box");
  ASSERT_TRUE(rect.has_value());
  EditorShellTestAccess::App(shell).setSelection(*rect);

  window.beginFrame();
  EditorShellTestAccess::RenderSidebars(shell);
  window.endFrame();
  const auto inspections = EditorShellTestAccess::LayerThumbnailCacheInspections(shell);
  ASSERT_GT(inspections, 0u);
  const auto refreshCount = EditorShellTestAccess::LayerThumbnailRefreshCount(shell);

  ASSERT_TRUE(EditorShellTestAccess::BeginSelectedShapeDrag(shell, Vector2d(16.0, 16.0),
                                                            Box2d::FromXYWH(8.0, 8.0, 24.0, 24.0)));
  ASSERT_TRUE(EditorShellTestAccess::SelectToolIsDragging(shell));
  EditorShellTestAccess::SetSidebarSnapshotRefreshPending(shell, true);

  for (int frame = 0; frame < 3; ++frame) {
    SCOPED_TRACE(frame);
    window.beginFrame();
    const auto wakeSerial = window.wakeEventLoopRequestSerialForTesting();
    EditorShellTestAccess::RenderSidebars(shell);
    EXPECT_EQ(window.wakeEventLoopRequestSerialForTesting(), wakeSerial);
    EXPECT_EQ(EditorShellTestAccess::LayerThumbnailCacheInspections(shell), inspections);
    EXPECT_EQ(EditorShellTestAccess::LayerThumbnailRefreshCount(shell), refreshCount);
    EXPECT_TRUE(EditorShellTestAccess::SidebarSnapshotRefreshPending(shell));
    window.endFrame();
  }

  ASSERT_TRUE(EditorShellTestAccess::MoveSelectedShapeDrag(shell, Vector2d(20.0, 20.0)));
  EditorShellTestAccess::EndSelectedShapeDrag(shell, Vector2d(20.0, 20.0));
  ASSERT_FALSE(EditorShellTestAccess::SelectToolIsDragging(shell));

  window.beginFrame();
  EditorShellTestAccess::RenderSidebars(shell);
  EXPECT_GT(EditorShellTestAccess::LayerThumbnailCacheInspections(shell), inspections);
  EXPECT_GT(EditorShellTestAccess::LayerThumbnailRefreshCount(shell), refreshCount);
  window.endFrame();
}

TEST(EditorShellTest, AnimationPreviewDefersFontPreviewWorkUntilEditIsRestored) {
  gui::EditorWindow window = MakeHiddenWindow();
  ASSERT_TRUE(window.valid());
  EditorShell shell(
      window,
      OptionsWithSource(R"(<svg xmlns="http://www.w3.org/2000/svg" width="0" height="0"/>)"));
  ASSERT_TRUE(shell.valid());
  EditorShellTestAccess::PrepareSingleFontPreviewRequest(shell, "Bebas Neue");
  const auto requested = EditorShellTestAccess::RequestedAuxiliaryPreviewCount(shell);
  EditorShellTestAccess::SetAnimationPreview(shell, true);
  EditorShellTestAccess::AdvanceAnimationPreview(shell, 10.0);
  ASSERT_TRUE(EditorShellTestAccess::IsAnimationPreview(shell));
  ASSERT_FALSE(EditorShellTestAccess::AnimationResetPending(shell));
  EditorShellTestAccess::AdvanceVisiblePreviews(shell);
  EXPECT_EQ(EditorShellTestAccess::RequestedAuxiliaryPreviewCount(shell), requested);
  EXPECT_EQ(EditorShellTestAccess::PendingFontPreviewCount(shell), 1u);
  EditorShellTestAccess::SetAnimationPreview(shell, false);
  EditorShellTestAccess::AdvanceVisiblePreviews(shell);
  EXPECT_EQ(EditorShellTestAccess::RequestedAuxiliaryPreviewCount(shell), requested);
  EditorShellTestAccess::AdvanceAnimationPreview(shell, 11.0);
  EditorShellTestAccess::AdvanceVisiblePreviews(shell);
  EXPECT_GT(EditorShellTestAccess::RequestedAuxiliaryPreviewCount(shell), requested);
}

TEST(EditorShellTest, AnimationPreviewCancelsAndPreservesActiveFontPreview) {
  gui::EditorWindow window = MakeHiddenWindow();
  ASSERT_TRUE(window.valid());
  EditorShell shell(
      window,
      OptionsWithSource(R"(<svg xmlns="http://www.w3.org/2000/svg" width="0" height="0"/>)"));
  ASSERT_TRUE(shell.valid());
  auto& worker = EditorShellTestAccess::Coordinator(shell).renderWorker();
  worker.setSampleThumbnailRenderDelayForTesting(std::chrono::seconds(5));
  EditorShellTestAccess::PrepareSingleFontPreviewRequest(shell, "Bebas Neue");
  EditorShellTestAccess::AdvanceVisiblePreviews(shell);
  for (const tests::HangGuard guard;
       guard.active() && !worker.sampleThumbnailRenderStats().active;) {
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  ASSERT_TRUE(worker.sampleThumbnailRenderStats().active);
  EditorShellTestAccess::SetAnimationPreview(shell, true);
  EXPECT_EQ(EditorShellTestAccess::PendingFontPreviewCount(shell), 1u);
  for (const tests::HangGuard guard;
       guard.active() && worker.sampleThumbnailRenderStats().active;) {
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  EXPECT_FALSE(worker.sampleThumbnailRenderStats().active);
  EXPECT_EQ(worker.sampleThumbnailRenderStats().cancelled, 1u);
  EXPECT_EQ(EditorShellTestAccess::CachedFontPreviewCount(shell), 0u);
  worker.setSampleThumbnailRenderDelayForTesting(std::chrono::milliseconds(0));
  EditorShellTestAccess::SetAnimationPreview(shell, false);
  EditorShellTestAccess::AdvanceAnimationPreview(shell, 11.0);
  FormatBarFontPreview preview;
  for (const tests::HangGuard guard; guard.active() && !preview.available();) {
    EditorShellTestAccess::AdvanceVisiblePreviews(shell);
    preview = EditorShellTestAccess::FontPreviewForFamily(shell, "Bebas Neue");
    if (!preview.available()) {
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
  }
  EXPECT_TRUE(preview.available()) << "Returning to Edit must resume the cancelled font preview";
}

TEST(EditorShellTest, TextFormatBarPrewarmsCatalogFamilyInItsOwnFace) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(R"(<svg xmlns="http://www.w3.org/2000/svg"/>)"));
  ASSERT_TRUE(shell.valid());
  EXPECT_EQ(EditorShellTestAccess::CachedFontPreviewCount(shell), 0u)
      << "Background previews must leave construction responsive";

  EditorShellTestAccess::RequestFontPreviews(shell, {"Bebas Neue"});
  FormatBarFontPreview preview;
  for (const tests::HangGuard guard; guard.active() && !preview.available();) {
    EditorShellTestAccess::AdvanceFontPreviewGeneration(shell);
    preview = EditorShellTestAccess::FontPreviewForFamily(shell, "Bebas Neue");
    if (!preview.available()) {
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
  }
  EXPECT_TRUE(preview.available());
  EXPECT_EQ(EditorShellTestAccess::CachedFontPreviewCount(shell), 1u);
  EXPECT_EQ(preview.width, 196.0f);
  EXPECT_EQ(preview.height, 24.0f);
}

TEST(EditorShellTest, FontPreviewWarmsFromDiskBeforeWorkerRender) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }
  const auto cachePath =
      std::filesystem::temp_directory_path() /
      ("donner-preview-warm-" + std::to_string(reinterpret_cast<std::uintptr_t>(&window)));
  std::filesystem::create_directories(cachePath);
  auto options = OptionsWithSource(R"(<svg xmlns="http://www.w3.org/2000/svg"/>)");
  options.editorBuildInfo = "test-build\ntest-commit\n";
  options.fontPreviewCachePath = cachePath.string();
  {
    EditorShell shell(window, options);
    ASSERT_TRUE(shell.valid());
    EditorShellTestAccess::RequestFontPreviews(shell, {"Bebas Neue"});
    FormatBarFontPreview preview;
    for (const tests::HangGuard guard; guard.active() && !preview.available();) {
      EditorShellTestAccess::AdvanceFontPreviewGeneration(shell);
      preview = EditorShellTestAccess::FontPreviewForFamily(shell, "Bebas Neue");
      if (!preview.available()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
      }
    }
    ASSERT_TRUE(preview.available());
    const auto dependencies = EditorShellTestAccess::FontPreviewDependencies(shell, "Bebas Neue");
    ASSERT_EQ(dependencies.size(), 1u);
    EXPECT_EQ(dependencies.front().family, "bebas neue");
    EXPECT_FALSE(dependencies.front().availability.contentId.empty());
  }
  std::size_t svgCount = 0;
  for (const auto& entry : std::filesystem::directory_iterator(cachePath)) {
    if (entry.path().extension() == ".svg") {
      ++svgCount;
    }
  }
  EXPECT_EQ(svgCount, 1u);

  {
    EditorShell shell(window, options);
    ASSERT_TRUE(shell.valid());
    EditorShellTestAccess::RequestFontPreviews(shell, {"Bebas Neue"});
    EditorShellTestAccess::AdvanceFontPreviewGeneration(shell);
    EXPECT_EQ(EditorShellTestAccess::CachedFontPreviewCount(shell), 1u);
    EXPECT_TRUE(EditorShellTestAccess::FontPreviewForFamily(shell, "Bebas Neue").available());
  }
  std::filesystem::remove_all(cachePath);
}

TEST(EditorShellTest, PrivateUiRenderHelpersCoverPaneToolbarAndPanelStates) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  constexpr ImGuiWindowFlags kHostFlags =
      ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoSavedSettings;
  ImTextureID fontTextureBeforeSecondShell = 0;
  // INVARIANT: Run the collapsed-pane frame before ending the first shell and opening the
  // invalid document in the same window.
  {
    EditorShell shell(window, OptionsWithSource(kReferencedSvg));
    ASSERT_TRUE(shell.valid());
    auto target = EditorShellTestAccess::App(shell).document().document().querySelector("#target");
    ASSERT_TRUE(target.has_value());
    EditorShellTestAccess::App(shell).setSelection(*target);
    EditorShellTestAccess::ConfigureViewport(shell, Box2d::FromXYWH(0.0, 0.0, 120.0, 80.0));

    if (!ImGui::GetIO().Fonts->IsBuilt()) {
      ImGui::GetIO().Fonts->Build();
    }
    window.beginFrame();
    ImGuiIO& io = ImGui::GetIO();
    ASSERT_FALSE(io.Fonts->Fonts.empty());
    EditorShellTestAccess::RenderSourcePane(shell, /*paneOriginY=*/0.0f, /*paneHeight=*/180.0f,
                                            /*paneWidth=*/260.0f, io.Fonts->Fonts[0]);

    ImGui::SetNextWindowPos(ImVec2(280.0f, 0.0f), ImGuiCond_Always);
    ImGui::SetNextWindowSize(ImVec2(340.0f, 220.0f), ImGuiCond_Always);
    ImGui::Begin("EditorShellPrivateUiHost", nullptr, kHostFlags);
    EditorShellTestAccess::RenderFillStrokeToolbarWidget(shell);
    EditorShellTestAccess::RenderLayerPanelContents(shell);
    ImGui::End();

    EditorShellTestAccess::RenderSourcePaneSplitter(shell, /*windowWidth=*/640.0f,
                                                    /*paneOriginY=*/0.0f, /*paneHeight=*/220.0f,
                                                    /*sourcePaneWidth=*/260.0f);
    window.endFrame();
    fontTextureBeforeSecondShell = ImGui::GetIO().Fonts->TexID;
    ASSERT_NE(fontTextureBeforeSecondShell, 0u);

    EditorShellTestAccess::SetSourcePaneVisible(shell, false);
    EditorShellTestAccess::SetSourceFocusMode(shell, true);

    if (!ImGui::GetIO().Fonts->IsBuilt()) {
      ImGui::GetIO().Fonts->Build();
    }
    window.beginFrame();
    EditorShellTestAccess::RenderSourcePaneSplitter(shell, /*windowWidth=*/640.0f,
                                                    /*paneOriginY=*/0.0f, /*paneHeight=*/220.0f,
                                                    /*sourcePaneWidth=*/0.0f);
    window.endFrame();

    EXPECT_TRUE(shell.valid());
  }

  EditorShell invalidShell(window, OptionsWithSource("<svg><rect></svg>"));
  ASSERT_TRUE(invalidShell.valid());
  EXPECT_EQ(ImGui::GetIO().Fonts->TexID, fontTextureBeforeSecondShell)
      << "A second shell sharing the ImGui context must reuse its font atlas.";

  if (!ImGui::GetIO().Fonts->IsBuilt()) {
    ImGui::GetIO().Fonts->Build();
  }
  window.beginFrame();
  ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f), ImGuiCond_Always);
  ImGui::SetNextWindowSize(ImVec2(240.0f, 80.0f), ImGuiCond_Always);
  ImGui::Begin("EditorShellInvalidToolbarHost", nullptr, kHostFlags);
  EditorShellTestAccess::RenderFillStrokeToolbarWidget(invalidShell);
  EditorShellTestAccess::RenderLayerPanelContents(invalidShell);
  ImGui::End();
  window.endFrame();

  EXPECT_TRUE(invalidShell.valid());
}

TEST(EditorShellTest, SecondShellReusesAtlasFontsWithoutRenaming) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  // INVARIANT: The atlas belongs to the window, so font pointers remain valid after the first
  // shell ends. Construct the second shell only after releasing the shared render device.
  ImFontAtlas& atlas = *ImGui::GetIO().Fonts;
  int fontCount = 0;
  ImFont* codeFont = nullptr;
  ImFont* uiBoldFont = nullptr;
  {
    EditorShell shell(window, OptionsWithSource(kInitialSvg));
    ASSERT_TRUE(shell.valid());
    fontCount = atlas.Fonts.size();
    ASSERT_GT(fontCount, 0);
    codeFont = EditorShellTestAccess::CodeFont(shell);
    ASSERT_NE(codeFont, nullptr);
    uiBoldFont = EditorShellTestAccess::UiBoldFont(shell);
  }

  EditorShell second(window, OptionsWithSource(kInitialSvg));
  ASSERT_TRUE(second.valid());
  EXPECT_EQ(atlas.Fonts.size(), fontCount)
      << "A second shell must reuse the atlas fonts, not insert duplicates";
  EXPECT_EQ(EditorShellTestAccess::CodeFont(second), codeFont);
  EXPECT_EQ(EditorShellTestAccess::UiBoldFont(second), uiBoldFont);

  for (ImFont* font : atlas.Fonts) {
    ASSERT_NE(font, nullptr);
    ASSERT_NE(font->ConfigData, nullptr);
    for (int i = 0; i < font->ConfigDataCount; ++i) {
      const std::string name = font->ConfigData[i].Name;
      EXPECT_EQ(name.find("Donner"), std::string::npos)
          << "Editor fonts must keep their original ImGui names, found: " << name;
    }
  }

  ASSERT_EQ(codeFont->ConfigDataCount, 2);
  EXPECT_TRUE(codeFont->ConfigData[1].MergeMode)
      << "The code font must keep its merged symbol range";
}

#ifdef DONNER_EDITOR_WGPU
// INVARIANT: The constructor must not submit to the worker-owned device. UI-device submits
// also come from icon rasterization, so they cannot identify cursor work alone.
TEST(EditorShellTest, CursorRasterizationUsesOnlyTheUiDevice) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }
  ASSERT_NE(window.geodeDevice(), nullptr);
  ASSERT_NE(window.geodeFramebufferDevice(), nullptr);
  const std::uint64_t primaryBefore = window.geodeDevice()->runtimeDevice().lastSubmittedSerial();

  {
    EditorShell shell(window, OptionsWithSource(kInitialSvg));
    ASSERT_TRUE(shell.valid());
#ifndef __EMSCRIPTEN__
    ASSERT_THAT(EditorShellTestAccess::RotateCursorSetValid(shell), testing::IsFalse());
    // Complete a UI-only frame. Running the document renderer here would legitimately
    // advance the worker device and make this ownership test ambiguous.
    window.beginFrame();
    window.endFrame();
    const tests::HangGuard guard;
    while (!window.lastFullyPresentedDocumentFrame().has_value() && guard.active()) {
      window.pollIdleGpu();
    }
    ASSERT_THAT(window.lastFullyPresentedDocumentFrame(), testing::Optional(testing::_));
    EditorShellTestAccess::InitializeDeferredNativeCursors(shell);
    EXPECT_THAT(EditorShellTestAccess::RotateCursorSetValid(shell), testing::IsFalse());
    EditorShellTestAccess::InitializeDeferredNativeCursors(shell);
    EXPECT_EQ(EditorShellTestAccess::PeekIconRendererReadbacks(shell).count, 1);
#endif
    ASSERT_TRUE(EditorShellTestAccess::RotateCursorSetValid(shell));
  }

  EXPECT_EQ(window.geodeDevice()->runtimeDevice().lastSubmittedSerial(), primaryBefore)
      << "cursor setup rendered on the render worker's device from the UI thread";
}
#endif

#if defined(DONNER_EDITOR_WGPU) && !defined(__EMSCRIPTEN__)
// The editor application asks for the filter programs ahead of the first filter: the window's
// context has them once the shell exists, and the render worker's gets them while the worker is
// idle. A shell that was not asked leaves both contexts without them.
TEST(EditorShellTest, FilterProgramsArePreparedOnlyWhenAsked) {
  for (const bool prepare : {false, true}) {
    SCOPED_TRACE(prepare ? "asked" : "default");
    gui::EditorWindow window = MakeHiddenWindow();
    if (!window.valid()) {
      GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
    }
    EditorShellOptions options = OptionsWithSource(kInitialSvg);
    options.prepareFilterPrograms = prepare;
    EditorShell shell(window, std::move(options));
    ASSERT_TRUE(shell.valid());
    EXPECT_EQ(window.geodeDevice()->filterEngineIfBuilt(), nullptr)
        << "the worker rendered nothing yet";
    EXPECT_EQ(window.geodeFramebufferDevice()->filterEngineIfBuilt() != nullptr, prepare);

    ASSERT_NO_FATAL_FAILURE(RunIdleFramesToQuiescence(window, shell, 3));
    for (const tests::HangGuard guard;
         prepare && window.geodeDevice()->filterEngineIfBuilt() == nullptr && guard.active();) {
      RunShellFrame(window, shell);
    }
    EXPECT_EQ(window.geodeDevice()->filterEngineIfBuilt() != nullptr, prepare);
    EXPECT_EQ(window.geodeFramebufferDevice()->filterEngineIfBuilt() != nullptr, prepare);
  }
}

// Closing the editor while the worker still builds the programs must not wait for all of them or
// fail.
TEST(EditorShellTest, ClosingWhileFilterProgramsAreBuiltIsClean) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }
  std::atomic<bool> stepStarted{false};
  std::promise<void> closing;
  std::shared_future<void> closingStarted = closing.get_future().share();
  {
    EditorShellOptions options = OptionsWithSource(kInitialSvg);
    options.prepareFilterPrograms = true;
    EditorShell shell(window, std::move(options));
    ASSERT_TRUE(shell.valid());
    // The step the option installs, held until the shell is about to close.
    EditorShellTestAccess::Coordinator(shell).renderWorker().setIdleWarmup(
        [context = window.geodeDevice(), &stepStarted, closingStarted] {
          stepStarted.store(true, std::memory_order_release);
          closingStarted.wait();
          return context->buildFilterEngineStep();
        });
    for (const tests::HangGuard guard;
         !stepStarted.load(std::memory_order_acquire) && guard.active();) {
      RunShellFrame(window, shell);
    }
    EXPECT_TRUE(stepStarted.load(std::memory_order_acquire))
        << "Premise: the worker must be building a program when the shell closes";
    closing.set_value();
  }
  EXPECT_FALSE(window.geodeDevice()->isDeviceLost());

  // The next shell on the window finds the context usable and completes what the first one left.
  (void)window.geodeDevice()->filterEngine();
  EXPECT_NE(window.geodeDevice()->filterEngineIfBuilt(), nullptr);
  EditorShell next(window, OptionsWithSource(kInitialSvg));
  EXPECT_TRUE(next.valid());
  ASSERT_NO_FATAL_FAILURE(RunIdleFramesToQuiescence(window, next, 1));
}
#endif

// INVARIANT: Two live shells would drive a single window's render device from two threads.
// Reject the second construction before corruption and allow reuse after shutdown.
TEST(EditorShellDeathTest, SecondLiveShellOverOneWindowAborts) {
  GTEST_FLAG_SET(death_test_style, "threadsafe");
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }
  EXPECT_FALSE(window.hasAttachedShell());
  {
    EditorShell shell(window, OptionsWithSource(kInitialSvg));
    ASSERT_TRUE(shell.valid());
    EXPECT_TRUE(window.hasAttachedShell());
    EXPECT_DEATH(
        { EditorShell second(window, OptionsWithSource(kInitialSvg)); },
        "hosts at most one live EditorShell");
  }
  EXPECT_FALSE(window.hasAttachedShell());

  EditorShell next(window, OptionsWithSource(kInitialSvg));
  EXPECT_TRUE(next.valid());
  EXPECT_TRUE(window.hasAttachedShell());
}

TEST(EditorShellTest, SourcePaneSplitterDragCollapsesPane) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kInitialSvg, "initial.svg"));
  ASSERT_TRUE(shell.valid());
  EditorShellTestAccess::SetSourcePaneVisible(shell, true);

  const Box2d sourceRect = RenderSourcePaneSplitterFrame(
      window, shell, /*sourcePaneWidth=*/260.0f, ImVec2(-100.0f, -100.0f), /*mouseDown=*/false);
  const ImVec2 sourceCenter(
      static_cast<float>((sourceRect.topLeft.x + sourceRect.bottomRight.x) * 0.5),
      static_cast<float>((sourceRect.topLeft.y + sourceRect.bottomRight.y) * 0.5));
  RenderSourcePaneSplitterFrame(window, shell, /*sourcePaneWidth=*/260.0f, sourceCenter,
                                /*mouseDown=*/true);
  RenderSourcePaneSplitterFrame(window, shell, /*sourcePaneWidth=*/260.0f,
                                ImVec2(sourceCenter.x - 120.0f, sourceCenter.y),
                                /*mouseDown=*/true);

  EXPECT_FALSE(EditorShellTestAccess::SourcePaneVisible(shell));
}

TEST(EditorShellTest, SourcePaneSplitterDragExpandsVisiblePane) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kInitialSvg, "initial.svg"));
  ASSERT_TRUE(shell.valid());

  EditorShellTestAccess::SetSourcePaneVisible(shell, true);
  EditorShellTestAccess::SetSourcePaneWidth(shell, 260.0f);
  const Box2d sourceRect = RenderSourcePaneSplitterFrame(window, shell, /*sourcePaneWidth=*/260.0f,
                                                         ImVec2(-100.0f, -100.0f),
                                                         /*mouseDown=*/false,
                                                         /*windowWidth=*/1000.0f);
  const ImVec2 sourceCenter(
      static_cast<float>((sourceRect.topLeft.x + sourceRect.bottomRight.x) * 0.5),
      static_cast<float>((sourceRect.topLeft.y + sourceRect.bottomRight.y) * 0.5));
  RenderSourcePaneSplitterFrame(window, shell, /*sourcePaneWidth=*/260.0f, sourceCenter,
                                /*mouseDown=*/true, /*windowWidth=*/1000.0f);
  RenderSourcePaneSplitterFrame(window, shell, /*sourcePaneWidth=*/260.0f,
                                ImVec2(sourceCenter.x + 80.0f, sourceCenter.y),
                                /*mouseDown=*/true, /*windowWidth=*/1000.0f);

  EXPECT_TRUE(EditorShellTestAccess::SourcePaneVisible(shell));
  EXPECT_GT(EditorShellTestAccess::SourcePaneWidth(shell), 260.0f);
}

TEST(EditorShellTest, SourcePaneRevealRailOpensOnClick) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kInitialSvg, "initial.svg"));
  ASSERT_TRUE(shell.valid());
  ASSERT_FALSE(EditorShellTestAccess::SourcePaneVisible(shell));

  RenderSourcePaneSplitterFrame(window, shell, /*sourcePaneWidth=*/0.0f, ImVec2(-100.0f, -100.0f),
                                /*mouseDown=*/false);
  const ImVec2 center(16.0f, 110.0f);
  RenderSourcePaneSplitterFrame(window, shell, /*sourcePaneWidth=*/0.0f, center,
                                /*mouseDown=*/false);
  RenderSourcePaneSplitterFrame(window, shell, /*sourcePaneWidth=*/0.0f, center,
                                /*mouseDown=*/true);
  RenderSourcePaneSplitterFrame(window, shell, /*sourcePaneWidth=*/0.0f, center,
                                /*mouseDown=*/false);

  EXPECT_TRUE(EditorShellTestAccess::SourcePaneVisible(shell));
}

TEST(EditorShellTest, FillStrokeToolbarMouseHitTestingCoversChipsSwatchesAndTooltips) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kPaintToolbarSvg, "paint_toolbar.svg"));
  ASSERT_TRUE(shell.valid());
  svg::SVGDocument& document = EditorShellTestAccess::App(shell).document().document();

  auto selectById = [&](std::string_view id) {
    std::optional<svg::SVGElement> element = document.querySelector("#" + std::string(id));
    ASSERT_TRUE(element.has_value()) << id;
    EditorShellTestAccess::App(shell).setSelection(*element);
  };

  constexpr ImVec2 kCursor(20.0f, 40.0f);
  constexpr ImVec2 kStrokeChip(98.0f, 72.0f);
  constexpr ImVec2 kFillChip(98.0f, 49.0f);
  constexpr ImVec2 kStrokeSwatchOnly(57.0f, 76.0f);
  constexpr ImVec2 kFillSwatchOnly(28.0f, 48.0f);
  constexpr ImVec2 kWidgetBackground(88.0f, 80.0f);

  selectById("local");
  RunFramesUntilDisplayedSelectionBounds(window, shell);
  EditorShellTestAccess::SetSourcePaneVisible(shell, false);
  ClickToolbar(window, shell, kCursor, kFillChip);
  ClickToolbar(window, shell, kCursor, kStrokeChip);
  RenderToolbarFrame(window, shell, kCursor, kStrokeChip, /*mouseDown=*/false);
  ClickToolbar(window, shell, kCursor, kFillSwatchOnly);
  ClickToolbar(window, shell, kCursor, kStrokeSwatchOnly);
  ClickToolbar(window, shell, kCursor, kWidgetBackground);

  for (std::string_view id : {"missing", "contextual", "styled-none-attribute", "external"}) {
    selectById(id);
    RenderToolbarFrame(window, shell, kCursor, kFillChip, /*mouseDown=*/false);
  }

  EXPECT_TRUE(shell.valid());
}

struct PaintSwapFallbackCase {
  const char* name;
  const char* value;
  const char* reference = "#missing";
};

class PaintSwapFallbackTest : public testing::TestWithParam<PaintSwapFallbackCase> {};

TEST_P(PaintSwapFallbackTest, ToolbarSwapPreservesPaintAndSourceRoundTrip) {
  const PaintSwapFallbackCase testCase = GetParam();
  const auto sourceFor = [](std::string_view fill, std::string_view stroke) {
    return std::string(R"(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64" )") +
           R"(color="#336699"><defs><linearGradient id="paint">)" +
           R"(<stop offset="0" stop-color="red"/><stop offset="1" stop-color="blue"/>)" +
           R"(</linearGradient></defs><rect id="target" x="12" y="12" width="40" height="40" )" +
           R"(stroke-width="4" fill=")" + std::string(fill) + R"(" stroke=")" +
           std::string(stroke) + R"("/></svg>)";
  };
  const std::string referencedPaint =
      std::string("url(") + testCase.reference + ")" +
      (std::string_view(testCase.value).empty() ? "" : std::string(" ") + testCase.value);
  const std::string initialSource = sourceFor(referencedPaint, "blue");
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(initialSource, "paint_fallback.svg"));
  ASSERT_EQ(shell.valid(), true);
  EditorApp& app = EditorShellTestAccess::App(shell);
  svg::SVGDocument& document = app.document().document();
  const auto target = document.querySelector("#target");
  ASSERT_THAT(target, testing::Ne(std::nullopt));
  app.setSelection(*target);
  svg::Renderer actualRenderer;
  actualRenderer.draw(document);
  const svg::RendererBitmap before = actualRenderer.takeSnapshot();
  const svg::PaintServer initialFill = target->getComputedStyle().fill.get().value();
  const svg::PaintServer initialStroke = target->getComputedStyle().stroke.get().value();

  constexpr ImVec2 kCursor(20.0f, 40.0f);
  const auto layout = internal::ComputeFillStrokeWidgetLayout(kCursor, ImVec2(138.0f, 70.0f));
  const ImVec2 swapCenter((layout.swapMin.x + layout.swapMax.x) * 0.5f,
                          (layout.swapMin.y + layout.swapMax.y) * 0.5f);
  ClickToolbar(window, shell, kCursor, swapCenter);
  actualRenderer.draw(document);
  EXPECT_THAT(target->getComputedStyle().fill.get(), testing::Optional(initialStroke));
  EXPECT_THAT(target->getComputedStyle().stroke.get(), testing::Optional(initialFill));

  EditorApp expected;
  ASSERT_EQ(expected.loadFromString(sourceFor("blue", referencedPaint)), true);
  svg::Renderer expectedRenderer;
  expectedRenderer.draw(expected.document().document());
  tests::CompareBitmapToBitmap(actualRenderer.takeSnapshot(), expectedRenderer.takeSnapshot(),
                               std::string("paint_swap_") + testCase.name,
                               tests::PixelmatchIdentityParams());

  EditorApp roundTrip;
  ASSERT_EQ(roundTrip.loadFromString(document.source()), true);
  const auto reparsed = roundTrip.document().document().querySelector("#target");
  ASSERT_THAT(reparsed, testing::Ne(std::nullopt));
  EXPECT_THAT(reparsed->getComputedStyle().fill.get(), testing::Optional(initialStroke));
  EXPECT_THAT(reparsed->getComputedStyle().stroke.get(), testing::Optional(initialFill));

  ClickToolbar(window, shell, kCursor, swapCenter);
  actualRenderer.draw(document);
  EXPECT_THAT(target->getComputedStyle().fill.get(), testing::Optional(initialFill));
  EXPECT_THAT(target->getComputedStyle().stroke.get(), testing::Optional(initialStroke));
  tests::CompareBitmapToBitmap(actualRenderer.takeSnapshot(), before,
                               std::string("paint_swap_back_") + testCase.name,
                               tests::PixelmatchIdentityParams());
}

INSTANTIATE_TEST_SUITE_P(UnresolvedPaint, PaintSwapFallbackTest,
                         testing::Values(PaintSwapFallbackCase{"red", "red"},
                                         PaintSwapFallbackCase{"alpha", "#33669980"},
                                         PaintSwapFallbackCase{"currentColor", "currentColor"},
                                         PaintSwapFallbackCase{"none", "none"},
                                         PaintSwapFallbackCase{"referenceOnly", "", "#paint"}),
                         [](const testing::TestParamInfo<PaintSwapFallbackCase>& info) {
                           return info.param.name;
                         });

TEST(EditorShellTest, FillStrokeSwapAppearanceDoesNotTrackWorkerBusyState) {
  for (const bool preview : {false, true}) {
    SCOPED_TRACE(preview);
    gui::EditorWindow window = MakeHiddenWindow();
    ASSERT_THAT(window.valid(), testing::IsTrue());
    EditorShell shell(window, OptionsWithSource(kInitialSvg, "animation_toolbar.svg"));
    ASSERT_THAT(shell.valid(), testing::IsTrue());
    EditorShellTestAccess::ConfigureViewport(shell, Box2d::FromXYWH(0, 0, 120, 80));
    EditorShellTestAccess::SetAnimationPreview(shell, preview);
    constexpr ImVec2 kCursor(20.0f, 40.0f);
    constexpr ImU32 kEnabledSwap = IM_COL32(215, 222, 232, 255);
    constexpr ImU32 kDisabledSwap = IM_COL32(120, 126, 134, 255);
    const auto checkAppearance = [&] {
      EXPECT_THAT(DrawDataContainsColor(kEnabledSwap), testing::Eq(!preview));
      EXPECT_THAT(DrawDataContainsColor(kDisabledSwap), testing::Eq(preview));
    };
    RenderToolbarFrame(window, shell, kCursor, ImVec2(-100, -100), false);
    checkAppearance();
    RenderWorker& renderer = shell.renderWorkerForReplay();
    renderer.setReplayDocumentAccessBlockedForTesting(true);
    EditorShellTestAccess::BeginDelayedRender(shell, std::chrono::milliseconds(0));
    ASSERT_THAT(renderer.isBusy(), testing::IsTrue());
    RenderToolbarFrame(window, shell, kCursor, ImVec2(-100, -100), false);
    checkAppearance();
    renderer.setReplayDocumentAccessBlockedForTesting(false);
    renderer.cancelInFlight();
    ASSERT_THAT(tests::WaitForNoRenderInFlight(renderer), testing::IsTrue());
    std::ignore = renderer.pollResult();
    RenderToolbarFrame(window, shell, kCursor, ImVec2(-100, -100), false);
    checkAppearance();
  }
}

TEST(EditorShellTest, FillStrokeToolbarKeepsChosenPaintVisibleWhileRendererIsBusy) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kInitialSvg, "initial.svg"));
  ASSERT_TRUE(shell.valid());
  EditorShellTestAccess::ConfigureViewport(shell, Box2d::FromXYWH(0.0, 0.0, 120.0, 80.0));
  std::optional<svg::SVGElement> target =
      EditorShellTestAccess::App(shell).document().document().querySelector("#target");
  ASSERT_TRUE(target.has_value());
  EditorShellTestAccess::App(shell).setSelection(*target);

  constexpr std::string_view kDifferentAuthoringFill = "#ff00aa";
  EditorShellTestAccess::App(shell).setActiveFill(kDifferentAuthoringFill);
  constexpr ImVec2 kCursor(20.0f, 40.0f);
  RenderToolbarFrame(window, shell, kCursor, ImVec2(-100.0f, -100.0f), /*mouseDown=*/false);
  const std::uint64_t liveSelectionReadsBeforeHandoff =
      EditorShellTestAccess::ToolbarLiveSelectionIdentityReads(shell);
  RenderWorker& renderer =
      EditorShellTestAccess::BeginDelayedRender(shell, std::chrono::milliseconds(500));
  ASSERT_TRUE(renderer.isBusy());

  RenderToolbarFrame(window, shell, kCursor, ImVec2(-100.0f, -100.0f), /*mouseDown=*/false);
  EXPECT_EQ(EditorShellTestAccess::ToolbarLiveSelectionIdentityReads(shell),
            liveSelectionReadsBeforeHandoff)
      << "A busy toolbar frame must reuse the pre-handoff selection identity without resolving "
         "the worker-owned registry";
  EXPECT_TRUE(DrawDataContainsColor(IM_COL32(0x33, 0x66, 0xcc, 0xff)))
      << "The selected element's fill swatch must not change while its render is in flight";
  EXPECT_FALSE(DrawDataContainsColor(IM_COL32(0xff, 0x00, 0xaa, 0xff)))
      << "A busy frame must not replace the selected fill with the authoring fill";

  renderer.cancelInFlight();
  EXPECT_TRUE(tests::WaitForNoRenderInFlight(renderer));
  std::ignore = renderer.pollResult();
  renderer.setReplayRenderDelayForTesting(std::chrono::milliseconds(0));
}

TEST(EditorShellTest, ReplayCostEstimatesReadTheDocumentWhileTheWorkerRendersIt) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kInitialSvg, "initial.svg"));
  ASSERT_TRUE(shell.valid());
  EditorShellTestAccess::ConfigureViewport(shell, Box2d::FromXYWH(0.0, 0.0, 120.0, 80.0));
  RenderWorker& renderer =
      EditorShellTestAccess::BeginDelayedRender(shell, std::chrono::milliseconds(20));
  ASSERT_TRUE(renderer.isBusy());

  // INVARIANT: Replay's per-frame estimator reads the document while the worker can prepare it.
  // It must take the same document guard as other readers.
  int estimates = 0;
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
  do {
    const repro::ReplayInputFrameCost cost =
        shell.estimateReplayInputCostForTesting(repro::ReproFrame{});
    EXPECT_TRUE(cost.valid);
    ++estimates;
    std::this_thread::sleep_for(std::chrono::microseconds(200));
  } while (!renderer.waitUntilNoRenderInFlightForTesting(std::chrono::steady_clock::now()) &&
           std::chrono::steady_clock::now() < deadline);

  EXPECT_THAT(estimates, testing::Gt(0));
  EXPECT_TRUE(tests::WaitForNoRenderInFlight(renderer));
  std::ignore = renderer.pollResult();
  renderer.setReplayRenderDelayForTesting(std::chrono::milliseconds(0));
}

TEST(EditorShellTest, FillStrokeToolbarStaysVisuallyStableDuringShapeDrag) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kStyledSvg, "styled.svg"));
  ASSERT_TRUE(shell.valid());
  EditorShellTestAccess::ConfigureViewport(shell, Box2d::FromXYWH(0.0, 0.0, 120.0, 80.0));
  std::optional<svg::SVGElement> target =
      EditorShellTestAccess::App(shell).document().document().querySelector("#target");
  ASSERT_TRUE(target.has_value());
  EditorShellTestAccess::App(shell).setSelection(*target);
  ASSERT_TRUE(EditorShellTestAccess::BeginSelectedShapeDrag(
      shell, Vector2d(20.0, 20.0), Box2d::FromXYWH(10.0, 12.0, 40.0, 24.0)));

  constexpr ImVec2 kCursor(20.0f, 40.0f);
  constexpr ImU32 kEnabledSwap = IM_COL32(215, 222, 232, 255);
  constexpr ImU32 kDisabledSwap = IM_COL32(120, 126, 134, 255);
  const auto expectStableDragChrome = [&]() {
    EXPECT_TRUE(DrawDataContainsColor(kDisabledSwap));
    EXPECT_FALSE(DrawDataContainsColor(kEnabledSwap));
    EXPECT_TRUE(DrawDataContainsColor(IM_COL32(255, 0, 0, 255))) << "Fill swatch changed";
    EXPECT_TRUE(DrawDataContainsColor(IM_COL32(0, 0, 255, 255))) << "Stroke swatch changed";
  };

  RenderToolbarFrame(window, shell, kCursor, ImVec2(-100.0f, -100.0f), /*mouseDown=*/false);
  expectStableDragChrome();
}

TEST(EditorShellTest, FillStrokeToolbarCapturesNewSelectionBeforeFreezingShapeDrag) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window,
                    OptionsWithSource(kPaintSnapshotSelectionChangeSvg, "paint_selection.svg"));
  ASSERT_TRUE(shell.valid());
  EditorShellTestAccess::ConfigureViewport(shell, Box2d::FromXYWH(0.0, 0.0, 120.0, 80.0));
  svg::SVGDocument& document = EditorShellTestAccess::App(shell).document().document();
  std::optional<svg::SVGElement> first = document.querySelector("#first");
  std::optional<svg::SVGElement> second = document.querySelector("#second");
  ASSERT_TRUE(first.has_value());
  ASSERT_TRUE(second.has_value());

  constexpr ImVec2 kCursor(20.0f, 40.0f);
  EditorShellTestAccess::App(shell).setSelection(*first);
  RenderToolbarFrame(window, shell, kCursor, ImVec2(-100.0f, -100.0f), /*mouseDown=*/false);
  ASSERT_TRUE(DrawDataContainsColor(IM_COL32(255, 0, 0, 255)));

  EditorShellTestAccess::App(shell).setSelection(*second);
  ASSERT_TRUE(EditorShellTestAccess::BeginSelectedShapeDrag(
      shell, Vector2d(75.0, 20.0), Box2d::FromXYWH(65.0, 12.0, 40.0, 24.0)));
  RenderToolbarFrame(window, shell, kCursor, ImVec2(-100.0f, -100.0f), /*mouseDown=*/false);

  EXPECT_TRUE(DrawDataContainsColor(IM_COL32(0, 0, 255, 255)))
      << "The drag must freeze the newly selected element's fill";
  EXPECT_FALSE(DrawDataContainsColor(IM_COL32(255, 0, 0, 255)))
      << "The drag must not replay the previous selection's fill";
}

TEST(EditorShellTest, ToolPaletteSelectCommitsOpenPenPath) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kInitialSvg, "initial.svg"));
  ASSERT_TRUE(shell.valid());
  EditorShellTestAccess::ConfigureViewport(shell, Box2d::FromXYWH(0.0, 0.0, 120.0, 80.0));
  DriveGlobalShortcut(shell, {ImGuiKey_P});
  ASSERT_TRUE(EditorShellTestAccess::ActiveToolIsPen(shell));

  shell.queueDocumentSpaceReplayInputForTesting(EditorShellDocumentReplayInput{
      .documentPoint = Vector2d(5.0, 6.0),
      .leftMouseDown = true,
      .leftMousePressed = true,
  });
  EditorShellTestAccess::ApplyPendingDocumentSpaceReplayInput(shell);
  shell.queueDocumentSpaceReplayInputForTesting(EditorShellDocumentReplayInput{
      .documentPoint = Vector2d(5.0, 6.0),
      .leftMouseReleased = true,
  });
  EditorShellTestAccess::ApplyPendingDocumentSpaceReplayInput(shell);

  shell.queueDocumentSpaceReplayInputForTesting(EditorShellDocumentReplayInput{
      .documentPoint = Vector2d(25.0, 16.0),
      .leftMouseDown = true,
      .leftMousePressed = true,
  });
  EditorShellTestAccess::ApplyPendingDocumentSpaceReplayInput(shell);
  shell.queueDocumentSpaceReplayInputForTesting(EditorShellDocumentReplayInput{
      .documentPoint = Vector2d(25.0, 16.0),
      .leftMouseReleased = true,
  });
  EditorShellTestAccess::ApplyPendingDocumentSpaceReplayInput(shell);
  ASSERT_TRUE(EditorShellTestAccess::PenToolIsDrafting(shell));

  constexpr ImVec2 kPaneOrigin(20.0f, 30.0f);
  constexpr ImVec2 kContentRegion(400.0f, 260.0f);
  const Box2d palette =
      EditorShellTestAccess::ToolPaletteScreenRect(shell, kPaneOrigin, kContentRegion);
  const ImVec2 selectCenter(static_cast<float>(palette.topLeft.x + 20.0),
                            static_cast<float>(palette.topLeft.y + 20.0));

  RenderToolPaletteFrame(window, shell, kPaneOrigin, kContentRegion,
                         ImVec2(selectCenter.x, selectCenter.y), /*mouseDown=*/false);
  RenderToolPaletteFrame(window, shell, kPaneOrigin, kContentRegion, selectCenter,
                         /*mouseDown=*/false);
  RenderToolPaletteFrame(window, shell, kPaneOrigin, kContentRegion, selectCenter,
                         /*mouseDown=*/true);
  RenderToolPaletteFrame(window, shell, kPaneOrigin, kContentRegion, selectCenter,
                         /*mouseDown=*/false);

  EXPECT_TRUE(EditorShellTestAccess::ActiveToolIsSelect(shell));
  EXPECT_FALSE(EditorShellTestAccess::PenToolIsDrafting(shell));
  EXPECT_NE(EditorShellTestAccess::App(shell).document().document().source().find("<path"),
            std::string_view::npos);
}

TEST(EditorShellTest, HighlightSelectionSourceHandlesTextOriginAndClearedSelection) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kStyledSvg, "styled.svg"));
  ASSERT_TRUE(shell.valid());
  auto target = EditorShellTestAccess::App(shell).document().document().querySelector("#target");
  ASSERT_TRUE(target.has_value());

  EditorShellTestAccess::SetSourceSelectionOriginatedInText(shell, true);
  EditorShellTestAccess::App(shell).setSelection(*target);

  EXPECT_TRUE(EditorShellTestAccess::HighlightSelectionSourceIfNeeded(shell));
  EXPECT_FALSE(EditorShellTestAccess::SourceSelectionOriginatedInText(shell));
  EXPECT_FALSE(EditorShellTestAccess::PreserveSourceEditFocusCursor(shell));
  EXPECT_TRUE(EditorShellTestAccess::Source(shell).hasFocusPartition());

  EXPECT_FALSE(EditorShellTestAccess::HighlightSelectionSourceIfNeeded(shell));

  EditorShellTestAccess::App(shell).clearSelection();
  EXPECT_TRUE(EditorShellTestAccess::HighlightSelectionSourceIfNeeded(shell));
  EXPECT_FALSE(EditorShellTestAccess::Source(shell).hasFocusPartition());
}

TEST(EditorShellTest, HighlightSelectionSourceClearsStalePreserveFlag) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kStyledSvg, "styled.svg"));
  ASSERT_TRUE(shell.valid());
  auto target = EditorShellTestAccess::App(shell).document().document().querySelector("#target");
  ASSERT_TRUE(target.has_value());
  EditorShellTestAccess::App(shell).setSelection(*target);
  ASSERT_TRUE(EditorShellTestAccess::HighlightSelectionSourceIfNeeded(shell));

  EditorShellTestAccess::SetSourceFocusMode(shell, false);
  EditorShellTestAccess::SetPreserveSourceEditFocusCursor(shell, true);

  EXPECT_FALSE(EditorShellTestAccess::HighlightSelectionSourceIfNeeded(shell));
  EXPECT_FALSE(EditorShellTestAccess::PreserveSourceEditFocusCursor(shell));
}

TEST(EditorShellTest, ReferenceHighlightActiveAndChipRectUseSelectionBoundsCache) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kReferencedSvg, "referenced.svg"));
  ASSERT_TRUE(shell.valid());
  auto target = EditorShellTestAccess::App(shell).document().document().querySelector("#target");
  ASSERT_TRUE(target.has_value());
  EditorShellTestAccess::App(shell).setSelection(*target);
  RunFramesUntilDisplayedSelectionBounds(window, shell);
  ASSERT_GT(EditorShellTestAccess::DisplayedSelectionBoundsCount(shell), 0u);
  EditorShellTestAccess::RefreshReferenceHighlightSummaryIfNeeded(shell);

  EXPECT_TRUE(EditorShellTestAccess::ReferenceHighlightElements(shell).empty());
  EditorShellTestAccess::SetReferenceHighlightActive(shell, true);
  EXPECT_EQ(EditorShellTestAccess::ReferenceHighlightElements(shell).size(), 2u);
  EXPECT_EQ(EditorShellTestAccess::CombinedSourcePreviewElements(shell).size(), 2u);

  const std::optional<Box2d> chipRect =
      EditorShellTestAccess::ReferenceHighlightChipScreenRect(shell, "refs 2");
  ASSERT_TRUE(chipRect.has_value());
  EXPECT_GT(chipRect->width(), 0.0);
  EXPECT_GT(chipRect->height(), 0.0);
  EXPECT_GE(chipRect->topLeft.x, shell.viewportForReadback().imageScreenRect().topLeft.x);
  EXPECT_GE(chipRect->topLeft.y, shell.viewportForReadback().imageScreenRect().topLeft.y);
}

TEST(EditorShellTest, ReferenceHighlightChipRendersHoverAndClickStates) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kReferencedSvg, "referenced.svg"));
  ASSERT_TRUE(shell.valid());
  auto target = EditorShellTestAccess::App(shell).document().document().querySelector("#target");
  ASSERT_TRUE(target.has_value());
  EditorShellTestAccess::App(shell).setSelection(*target);
  RunFramesUntilDisplayedSelectionBounds(window, shell);
  ASSERT_GT(EditorShellTestAccess::DisplayedSelectionBoundsCount(shell), 0u);
  EditorShellTestAccess::RefreshReferenceHighlightSummaryIfNeeded(shell);

  const std::optional<Box2d> chipRect =
      EditorShellTestAccess::ReferenceHighlightChipScreenRect(shell, "-> 2");
  ASSERT_TRUE(chipRect.has_value());
  const ImVec2 chipCenter(
      static_cast<float>((chipRect->topLeft.x + chipRect->bottomRight.x) * 0.5),
      static_cast<float>((chipRect->topLeft.y + chipRect->bottomRight.y) * 0.5));

  RenderReferenceHighlightChipFrame(window, shell, chipCenter, /*mouseDown=*/false);
  EXPECT_TRUE(EditorShellTestAccess::ReferenceHighlightChipHovered(shell));
  EXPECT_FALSE(EditorShellTestAccess::ReferenceHighlightActive(shell));

  RenderReferenceHighlightChipFrame(window, shell, chipCenter, /*mouseDown=*/true);
  EXPECT_TRUE(EditorShellTestAccess::ReferenceHighlightActive(shell));
  EXPECT_FALSE(EditorShellTestAccess::ReferenceHighlightElements(shell).empty());

  RenderReferenceHighlightChipFrame(window, shell, ImVec2(-100.0f, -100.0f),
                                    /*mouseDown=*/false);
  EXPECT_FALSE(EditorShellTestAccess::ReferenceHighlightChipHovered(shell));
  EXPECT_TRUE(EditorShellTestAccess::ReferenceHighlightActive(shell));
}

namespace {

bool DrawDataContainsPositionChip(EditorShell& shell, const Box2d& documentBounds,
                                  const ViewportState& viewport) {
  const std::string label = internal::SelectionPositionChipLabel(documentBounds);
  const auto rect = EditorShellTestAccess::SelectionSizeChipScreenRect(
      shell, label, viewport.documentToScreen(documentBounds.topLeft));
  if (!rect.has_value() || ImGui::GetDrawData() == nullptr) {
    return false;
  }
  ImFont* font = EditorShellTestAccess::SelectionChipFont(shell);
  ImDrawList expected(ImGui::GetDrawListSharedData());
  expected._ResetForNewFrame();
  expected.PushClipRectFullScreen();
  expected.PushTextureID(font->ContainerAtlas->TexID);
  expected.AddText(font, std::max(13.0f, ImGui::GetFontSize() - 2.0f),
                   ImVec2(static_cast<float>(rect->topLeft.x) + 6.0f,
                          static_cast<float>(rect->topLeft.y) + 3.0f),
                   IM_COL32_WHITE, label.c_str());
  expected.PopTextureID();
  expected.PopClipRect();
  if (expected.VtxBuffer.empty()) {
    return false;
  }
  const auto sameGlyphVertex = [](const ImDrawVert& actual, const ImDrawVert& reference) {
    return actual.pos.x == reference.pos.x && actual.pos.y == reference.pos.y &&
           actual.uv.x == reference.uv.x && actual.uv.y == reference.uv.y;
  };
  const ImDrawData& actual = *ImGui::GetDrawData();
  for (int index = 0; index < actual.CmdListsCount; ++index) {
    const auto& vertices = actual.CmdLists[index]->VtxBuffer;
    if (std::search(vertices.begin(), vertices.end(), expected.VtxBuffer.begin(),
                    expected.VtxBuffer.end(), sameGlyphVertex) != vertices.end()) {
      return true;
    }
  }
  return false;
}

}  // namespace

TEST(EditorShellTest, TextMovePositionChipTracksPresentedBoundsWhileWorkerIsHeld) {
  gui::EditorWindow window(TestWindowOptions({
      .title = "Text move coordinate chip",
      .initialWidth = 960,
      .initialHeight = 720,
      .forceOffscreenRenderTarget = true,
      .enableFramebufferReadback = true,
  }));
  ASSERT_THAT(window.valid(), testing::Eq(true));
  EditorShell shell(window, OptionsWithSource(
                                R"(<svg xmlns="http://www.w3.org/2000/svg" width="480" height="320">
        <rect width="480" height="320" fill="white"/>
        <text id="target" x="90" y="130" font-size="30">Move this text</text>
      </svg>)"));
  ASSERT_THAT(shell.valid(), testing::Eq(true));
  EditorApp& app = EditorShellTestAccess::App(shell);
  const auto target = app.document().document().querySelector("#target");
  ASSERT_THAT(target, testing::Optional(testing::_));
  app.setSelection(*target);
  RunFramesUntilDisplayedSelectionBounds(window, shell);
  auto frame = EditorShellTestAccess::Coordinator(shell).framePresentation();
  ASSERT_NE(frame, nullptr);
  ASSERT_THAT(frame->selectionBounds(), testing::Not(testing::IsEmpty()));
  const Box2d originalBounds = CombinedSelectionBounds(frame->selectionBounds());
  const Vector2d start = (originalBounds.topLeft + originalBounds.bottomRight) * 0.5;
  const auto capture = [&](const Vector2d& point, bool pressed, std::string_view name) {
    shell.queueDocumentSpaceReplayInputForTesting(EditorShellDocumentReplayInput{
        .documentPoint = point, .leftMouseDown = true, .leftMousePressed = pressed});
    const svg::RendererBitmap bitmap = CaptureShellFrame(window, shell);
    const char* directory = std::getenv("TEST_UNDECLARED_OUTPUTS_DIR");
    if (directory != nullptr && !name.empty()) {
      const auto path = std::filesystem::path(directory) / name;
      EXPECT_THAT(svg::RendererImageIO::writeRgbaPixelsToPngFile(
                      path.string().c_str(), bitmap.pixels, bitmap.dimensions.x,
                      bitmap.dimensions.y, bitmap.rowBytes / 4u),
                  testing::Eq(true));
    }
  };
  EditorShellTestAccess::HoldRenderResultsForPolls(shell, 64);
  capture(start, true, {});
  bool sawRetainedRaster = false;
  for (const Vector2d delta : {Vector2d(20.0, 12.0), Vector2d(40.0, 24.0), Vector2d(60.0, 36.0)}) {
    capture(start + delta, false, "text-drag-held.png");
    frame = EditorShellTestAccess::Coordinator(shell).framePresentation();
    ASSERT_NE(frame, nullptr);
    ASSERT_THAT(frame->selectionBounds(), testing::Not(testing::IsEmpty()));
    ASSERT_THAT(shell.layerInspectorStatusForReadback().activeDragPreview,
                testing::Optional(testing::_));
    sawRetainedRaster |= !frame->followsPointer();
    const Box2d bounds = CombinedSelectionBounds(frame->selectionBounds());
    EXPECT_THAT(DrawDataContainsPositionChip(shell, bounds, frame->viewport()), testing::Eq(true))
        << "The actual chip glyphs must show " << internal::SelectionPositionChipLabel(bounds)
        << " at the same bounds as the presented text; followsPointer=" << frame->followsPointer();
  }
  EXPECT_THAT(sawRetainedRaster, testing::Eq(true))
      << "The regression must exercise held text pixels, rather than only an affine tile preview";
  EXPECT_GT(shell.renderWorkerForReplay().replayResultHoldPollCountForTesting(), 0u)
      << "A real worker result must be held during the observed motion frames";
  shell.renderWorkerForReplay().releaseReplayResultHoldForTesting();
  bool advanced = false;
  for (const tests::HangGuard guard; guard.active();) {
    capture(start + Vector2d(60.0, 36.0), false, {});
    if (!shell.renderWorkerForReplay().waitUntilNoRenderInFlightForTesting(guard.deadline())) {
      break;
    }
    frame = EditorShellTestAccess::Coordinator(shell).framePresentation();
    if (frame != nullptr && !frame->selectionBounds().empty()) {
      const Box2d bounds = CombinedSelectionBounds(frame->selectionBounds());
      if (bounds.topLeft.x > originalBounds.topLeft.x + 50.0) {
        capture(start + Vector2d(60.0, 36.0), false, "text-drag-accepted.png");
        frame = EditorShellTestAccess::Coordinator(shell).framePresentation();
        const Box2d acceptedBounds = CombinedSelectionBounds(frame->selectionBounds());
        EXPECT_THAT(DrawDataContainsPositionChip(shell, acceptedBounds, frame->viewport()),
                    testing::Eq(true));
        advanced = true;
        break;
      }
    }
  }
  EXPECT_THAT(advanced, testing::Eq(true))
      << "Accepted text pixels must advance the chip coordinates";
}

TEST(EditorShellTest, SelectionChipBoundsIgnoreUnpresentedGestureIntent) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kInitialSvg, "initial.svg"));
  ASSERT_TRUE(shell.valid());
  auto target = EditorShellTestAccess::App(shell).document().document().querySelector("#target");
  ASSERT_TRUE(target.has_value());
  EditorShellTestAccess::App(shell).setSelection(*target);
  RunFramesUntilDisplayedSelectionBounds(window, shell);
  ASSERT_GT(EditorShellTestAccess::DisplayedSelectionBoundsCount(shell), 0u);

  const std::optional<Vector2d> baseAnchor =
      EditorShellTestAccess::SelectionChipAnchorScreen(shell);
  ASSERT_TRUE(baseAnchor.has_value());

  SelectTool::ActiveGesturePreview movePreview{
      .kind = SelectTool::ActiveGestureKind::Move,
      .startBoundsDoc = Box2d::FromXYWH(10.0, 12.0, 40.0, 24.0),
      .documentFromStartDocument = Transform2d::Translate(Vector2d(5.0, 7.0)),
  };
  const std::optional<Vector2d> moveAnchor =
      EditorShellTestAccess::SelectionChipAnchorScreen(shell, movePreview);
  const std::optional<Box2d> moveScreenBounds =
      EditorShellTestAccess::SelectionChipScreenBounds(shell, movePreview);
  ASSERT_TRUE(moveAnchor.has_value());
  ASSERT_TRUE(moveScreenBounds.has_value());
  EXPECT_THAT(*moveAnchor, testing::Eq(*baseAnchor));
  EXPECT_GT(moveScreenBounds->width(), 0.0);
  EXPECT_GT(moveScreenBounds->height(), 0.0);

  SelectTool::ActiveGesturePreview rotatePreview = movePreview;
  rotatePreview.kind = SelectTool::ActiveGestureKind::Rotate;
  rotatePreview.documentFromStartDocument = Transform2d::Rotate(0.25);
  const std::optional<Vector2d> rotateAnchor =
      EditorShellTestAccess::SelectionChipAnchorScreen(shell, rotatePreview);
  ASSERT_TRUE(rotateAnchor.has_value());
  EXPECT_THAT(*rotateAnchor, testing::Eq(*moveAnchor));

  const SelectionTransformHandleIntent resizeIntent{
      .kind = SelectionTransformHandleKind::Resize,
      .corner = SelectionTransformCorner::TopLeft,
  };
  RenderSelectionSizeChipFrame(window, shell, resizeIntent, std::nullopt);
  RenderSelectionSizeChipFrame(window, shell, SelectionTransformHandleIntent{}, movePreview);
  RenderSelectionSizeChipFrame(window, shell, SelectionTransformHandleIntent{}, rotatePreview);
  EXPECT_TRUE(shell.valid());

  EditorApp& app = EditorShellTestAccess::App(shell);
  app.setSelection(app.document().document().svgElement());
  EXPECT_THAT(EditorShellTestAccess::SelectionChipAnchorScreen(shell), testing::Eq(std::nullopt))
      << "A retained frame for another selection must not supply chip coordinates";
  app.clearSelection();
  EXPECT_THAT(EditorShellTestAccess::SelectionChipAnchorScreen(shell), testing::Eq(std::nullopt));
  app.setSelection(*target);
  EXPECT_THAT(EditorShellTestAccess::SelectionChipAnchorScreen(shell),
              testing::Optional(testing::_));
  ASSERT_THAT(app.loadFromString(kInitialSvg), testing::Eq(true));
  const auto replacement = app.document().document().querySelector("#target");
  ASSERT_THAT(replacement, testing::Optional(testing::_));
  app.setSelection(*replacement);
  EXPECT_THAT(EditorShellTestAccess::SelectionChipAnchorScreen(shell), testing::Eq(std::nullopt))
      << "Reused entity identifiers from a new document must not reuse the old frame's chip";
}

TEST(EditorShellTest, SourceHoverRangeGuardsRejectEmptyNoDocumentAndDirtySource) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  // INVARIANT: Put the foreign element in a plain EditorApp so the empty shell has no document
  // and the window still owns only one active render worker.
  {
    EditorApp foreignApp;
    ASSERT_TRUE(foreignApp.loadFromString(kStyledSvg));
    auto foreignTarget = foreignApp.document().document().querySelector("#target");
    ASSERT_TRUE(foreignTarget.has_value());

    EditorShell invalidShell(window, OptionsWithSource("<svg><rect></svg>", "broken.svg"));
    ASSERT_TRUE(invalidShell.valid());
    EXPECT_TRUE(EditorShellTestAccess::SourceHoverRangesForElements(invalidShell, {*foreignTarget})
                    .empty());
  }

  EditorShell shell(window, OptionsWithSource(kStyledSvg, "styled.svg"));
  ASSERT_TRUE(shell.valid());
  auto target = EditorShellTestAccess::App(shell).document().document().querySelector("#target");
  ASSERT_TRUE(target.has_value());

  EXPECT_TRUE(EditorShellTestAccess::SourceHoverRangesForElements(shell, {}).empty());

  EditorShellTestAccess::Source(shell).insertText(" ");
  EXPECT_TRUE(EditorShellTestAccess::SourceHoverRangesForElements(shell, {*target}).empty());
}

TEST(EditorShellTest, SourcePaneVisibilityNoOpsWhenAlreadyMatching) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kInitialSvg, "initial.svg"));
  ASSERT_TRUE(shell.valid());

  ASSERT_FALSE(EditorShellTestAccess::SourcePaneVisible(shell));
  EditorShellTestAccess::SetSourcePaneVisible(shell, false);
  EXPECT_FALSE(EditorShellTestAccess::SourcePaneVisible(shell));

  EditorShellTestAccess::SetSourcePaneVisible(shell, true);
  EXPECT_TRUE(EditorShellTestAccess::SourcePaneVisible(shell));
  EditorShellTestAccess::SetSourcePaneVisible(shell, true);
  EXPECT_TRUE(EditorShellTestAccess::SourcePaneVisible(shell));
}

TEST(EditorShellTest, SelectAllCanvasAndTextSelectionPreconditions) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  // INVARIANT: End the first shell before reusing its window and render device.
  {
    EditorShell shell(window, OptionsWithSource(kInitialSvg, "initial.svg"));
    ASSERT_TRUE(shell.valid());

    EXPECT_TRUE(EditorShellTestAccess::CanvasHasSelectableElements(shell));
    EditorShellTestAccess::SelectAllCanvasElements(shell);
    EXPECT_GT(EditorShellTestAccess::App(shell).selectedElements().size(), 1u);
    EXPECT_FALSE(EditorShellTestAccess::SelectionIsAllText(shell));

    auto label = EditorShellTestAccess::App(shell).document().document().querySelector("#label");
    ASSERT_TRUE(label.has_value());
    EditorShellTestAccess::App(shell).setSelection(*label);
    EXPECT_TRUE(EditorShellTestAccess::SelectionIsAllText(shell));

    EditorShellTestAccess::App(shell).clearSelection();
    EXPECT_FALSE(EditorShellTestAccess::SelectionIsAllText(shell));
  }

  EditorShell invalidShell(window, OptionsWithSource("<svg><rect></svg>", "broken.svg"));
  ASSERT_TRUE(invalidShell.valid());
  EXPECT_FALSE(EditorShellTestAccess::CanvasHasSelectableElements(invalidShell));
  EditorShellTestAccess::SelectAllCanvasElements(invalidShell);
  EXPECT_TRUE(EditorShellTestAccess::App(invalidShell).selectedElements().empty());
}

TEST(EditorShellTest, InspectorTextInputKeepsSelectAllFromChangingCanvasSelection) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kInitialSvg, "initial.svg"));
  ASSERT_TRUE(shell.valid());
  EditorApp& app = EditorShellTestAccess::App(shell);
  const auto target = app.document().document().querySelector("#target");
  ASSERT_TRUE(target.has_value());
  app.setSelection(*target);

  DriveGlobalShortcut(shell, {ImGuiKey_A}, /*ctrl=*/false, /*shift=*/false, /*super=*/true,
                      /*textInputActive=*/true);

  ASSERT_THAT(app.selectedElements(), testing::SizeIs(1));
  EXPECT_THAT(app.selectedElement()->id(), testing::Eq("target"));
}

TEST(EditorShellTest, ConvertSelectedTextToOutlinesGuardsNonTextSelection) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kInitialSvg, "initial.svg"));
  ASSERT_TRUE(shell.valid());

  auto target = EditorShellTestAccess::App(shell).document().document().querySelector("#target");
  ASSERT_TRUE(target.has_value());
  EditorShellTestAccess::App(shell).setSelection(*target);
  const std::string sourceBefore(EditorShellTestAccess::App(shell).document().document().source());

  EditorShellTestAccess::ConvertSelectedTextToOutlines(shell);
  (void)EditorShellTestAccess::FlushQueuedMutationAndRefreshOverlay(shell);

  EXPECT_EQ(EditorShellTestAccess::App(shell).document().document().source(), sourceBefore);
  EXPECT_TRUE(EditorShellTestAccess::LastConvertTextError(shell).empty());
  EXPECT_TRUE(EditorShellTestAccess::App(shell).document().document().querySelector("#target"));
}

TEST(EditorShellTest, ConvertSelectedTextToOutlinesReplacesTextWithPathGroup) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kInitialSvg, "initial.svg"));
  ASSERT_TRUE(shell.valid());

  auto label = EditorShellTestAccess::App(shell).document().document().querySelector("#label");
  ASSERT_TRUE(label.has_value());
  EditorShellTestAccess::App(shell).setSelection(*label);

  EditorShellTestAccess::ConvertSelectedTextToOutlines(shell);
  EXPECT_TRUE(EditorShellTestAccess::FlushQueuedMutationAndRefreshOverlay(shell));

  svg::SVGDocument& document = EditorShellTestAccess::App(shell).document().document();
  EXPECT_FALSE(document.querySelector("#label").has_value());
  ASSERT_TRUE(document.querySelector("#label_outlines").has_value());
  EXPECT_TRUE(document.querySelector("#label_outlines_0").has_value());
  EXPECT_NE(document.source().find(R"(id="label_outlines")"), std::string_view::npos);
  EXPECT_EQ(EditorShellTestAccess::App(shell).selectedElements().size(), 1u);
  EXPECT_EQ(EditorShellTestAccess::App(shell).selectedElements().front().id(), "label_outlines");
  EXPECT_TRUE(EditorShellTestAccess::LastConvertTextError(shell).empty());
}

TEST(EditorShellTest, ConvertSelectedTextToOutlinesCapacityRefusalPreservesText) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kInitialSvg, "initial.svg"));
  ASSERT_TRUE(shell.valid());
  auto& app = EditorShellTestAccess::App(shell);
  svg::SVGDocument& document = app.document().document();
  const auto label = document.querySelector("#label");
  ASSERT_THAT(label, testing::Ne(std::nullopt));
  app.setSelection(*label);
  const std::string sourceBefore(document.source());
  document.xmlDocument().setSourceEditTreeLimits(0, 128);

  EditorShellTestAccess::ConvertSelectedTextToOutlines(shell);
  (void)EditorShellTestAccess::FlushQueuedMutationAndRefreshOverlay(shell);

  EXPECT_THAT(document.source(), testing::Eq(sourceBefore));
  EXPECT_THAT(document.querySelector("#label"), testing::Optional(testing::Eq(*label)));
  EXPECT_THAT(document.querySelector("#label_outlines"), testing::Eq(std::nullopt));
  EXPECT_THAT(app.selectedElements(), testing::ElementsAre(*label));
  EXPECT_THAT(app.canUndo(), testing::Eq(false));
  EXPECT_THAT(app.isDirty(), testing::Eq(false));
  EXPECT_THAT(app.document().lastParseError(), testing::Eq(std::nullopt));
}

TEST(EditorShellTest, ConvertMultipleTextElementsToOutlinesUsesOneUndoEntry) {
  constexpr std::string_view source = R"svg(
<svg xmlns="http://www.w3.org/2000/svg" width="180" height="90">
  <text id="first" x="10" y="30">First</text>
  <text id="second" x="10" y="65">Second</text>
</svg>)svg";
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(source, "multiple-text.svg"));
  ASSERT_EQ(shell.valid(), true);
  auto& app = EditorShellTestAccess::App(shell);
  auto& document = app.document().document();
  svg::Renderer renderer;
  renderer.draw(document);
  app.setSelection({*document.querySelector("#first"), *document.querySelector("#second")});
  const std::string sourceBefore(document.source());

  EditorShellTestAccess::ConvertSelectedTextToOutlines(shell);
  ASSERT_THAT(EditorShellTestAccess::LastConvertTextError(shell), testing::IsEmpty());
  ASSERT_EQ(EditorShellTestAccess::FlushQueuedMutationAndRefreshOverlay(shell), true);
  EXPECT_EQ(document.querySelector("text").has_value(), false);
  EXPECT_EQ(document.querySelector("#first_outlines").has_value(), true);
  EXPECT_EQ(document.querySelector("#second_outlines").has_value(), true);
  EXPECT_THAT(app.selectedElements(), testing::SizeIs(2));
  ASSERT_EQ(app.canUndo(), true);

  app.undo();
  ASSERT_EQ(EditorShellTestAccess::FlushQueuedMutationAndRefreshOverlay(shell), true);
  EXPECT_EQ(app.document().document().source(), sourceBefore);
  EXPECT_EQ(app.canUndo(), false);
}

TEST(EditorShellTest, ConvertMultipleTextOutlinesCapacityRefusalRollsBackSelection) {
  constexpr std::string_view source =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg"><text id="first">ABC</text><text id="second">ABC</text></svg>)svg";
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(source, "multiple-text.svg"));
  ASSERT_TRUE(shell.valid());
  auto& app = EditorShellTestAccess::App(shell);
  svg::SVGDocument& document = app.document().document();
  svg::Renderer renderer;
  renderer.draw(document);
  const auto first = document.querySelector("#first");
  const auto second = document.querySelector("#second");
  ASSERT_THAT(first, testing::Ne(std::nullopt));
  ASSERT_THAT(second, testing::Ne(std::nullopt));
  app.setSelection({*first, *second});
  const std::string sourceBefore(document.source());
  document.xmlDocument().setSourceEditTreeLimits(10, 128);

  EditorShellTestAccess::ConvertSelectedTextToOutlines(shell);
  (void)EditorShellTestAccess::FlushQueuedMutationAndRefreshOverlay(shell);

  EXPECT_THAT(document.source(), testing::Eq(sourceBefore));
  EXPECT_THAT(document.querySelector("#first"), testing::Optional(testing::Eq(*first)));
  EXPECT_THAT(document.querySelector("#second"), testing::Optional(testing::Eq(*second)));
  EXPECT_THAT(document.querySelector("#first_outlines"), testing::Eq(std::nullopt));
  EXPECT_THAT(document.querySelector("#second_outlines"), testing::Eq(std::nullopt));
  EXPECT_THAT(app.selectedElements(), testing::ElementsAre(*first, *second));
  EXPECT_THAT(app.canUndo(), testing::Eq(false));
  EXPECT_THAT(app.isDirty(), testing::Eq(false));
}

TEST(EditorShellTest, RenderPaneDeferredEmptyClickStartsMarqueeAfterHold) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kInitialSvg, "initial.svg"));
  ASSERT_TRUE(shell.valid());
  EditorShellTestAccess::BufferPendingClick(shell, Vector2d(400.0, 300.0));
  EditorShellTestAccess::SetPendingSelectClickStartSeconds(shell, -1.0);

  ImGuiIO& io = ImGui::GetIO();
  io.DisplaySize = ImVec2(640.0f, 480.0f);
  io.AddMousePosEvent(-50.0f, -50.0f);
  io.AddMouseButtonEvent(0, true);

  window.beginFrame();
  EditorShellTestAccess::RenderRenderPane(
      shell, Vector2d(0.0, 0.0), Vector2d(320.0, 220.0),
      ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoSavedSettings);
  window.endFrame();

  EXPECT_FALSE(EditorShellTestAccess::HasPendingClick(shell));
  EXPECT_TRUE(EditorShellTestAccess::SelectToolIsMarqueeing(shell));
  EXPECT_TRUE(EditorShellTestAccess::RequestRenderAtEndOfFrame(shell));

  io.AddMouseButtonEvent(0, false);
  window.beginFrame();
  window.endFrame();
}

// INVARIANT: The selected root spans the canvas. Allowing it to use selected-bounds re-drag
// would intercept every click intended to select artwork.
TEST(EditorShellTest, RenderPaneClickSelectsChildWhileRootIsSelected) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kInitialSvg, "initial.svg"));
  ASSERT_TRUE(shell.valid());
  EditorShellTestAccess::ConfigureViewport(shell, Box2d::FromXYWH(0.0, 0.0, 120.0, 80.0));
  EditorApp& app = EditorShellTestAccess::App(shell);
  app.setSelection(app.document().document().svgElement());

  EditorShellTestAccess::BufferPendingClick(shell, Vector2d(30.0, 24.0));
  RenderPaneMouseFrame(window, shell, Vector2d(30.0, 24.0), /*mouseDown=*/false);

  EXPECT_THAT(app.selectedElement(),
              testing::Optional(
                  testing::Property("id", &svg::SVGElement::id, testing::Eq(RcString("target")))));
}

TEST(EditorShellTest, RenderPaneTextToolPlainClickCreatesNothing) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kInitialSvg, "initial.svg"));
  ASSERT_TRUE(shell.valid());
  EditorShellTestAccess::ConfigureViewport(shell, Box2d::FromXYWH(0.0, 0.0, 120.0, 80.0));
  const std::string sourceBefore(EditorShellTestAccess::App(shell).document().document().source());

  DriveGlobalShortcut(shell, {ImGuiKey_T});
  ASSERT_TRUE(EditorShellTestAccess::ActiveToolIsText(shell));

  EditorShellTestAccess::BufferPendingClick(shell, Vector2d(24.0, 34.0));
  RenderPaneMouseFrame(window, shell, Vector2d(24.0, 34.0), /*mouseDown=*/false);
  (void)EditorShellTestAccess::FlushQueuedMutationAndRefreshOverlay(shell);

  EXPECT_TRUE(EditorShellTestAccess::ActiveToolIsText(shell));
  EXPECT_FALSE(EditorShellTestAccess::App(shell).selectedElement().has_value());
  EXPECT_EQ(EditorShellTestAccess::App(shell).document().document().source(), sourceBefore);
}

TEST(EditorShellTest, RenderPaneTextToolDoubleClickCreatesTextSession) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kInitialSvg, "initial.svg"));
  ASSERT_TRUE(shell.valid());
  EditorShellTestAccess::ConfigureViewport(shell, Box2d::FromXYWH(0.0, 0.0, 120.0, 80.0));

  DriveGlobalShortcut(shell, {ImGuiKey_T});
  ASSERT_TRUE(EditorShellTestAccess::ActiveToolIsText(shell));

  MouseModifiers doubleClick;
  doubleClick.doubleClick = true;
  EditorShellTestAccess::BufferPendingClick(shell, Vector2d(24.0, 34.0), doubleClick);
  RenderPaneMouseFrame(window, shell, Vector2d(24.0, 34.0), /*mouseDown=*/false,
                       /*renderPaneOrigin=*/Vector2d(20.0, 30.0),
                       /*renderPaneSize=*/Vector2d(400.0, 260.0), /*shift=*/false,
                       /*option=*/false, /*command=*/false, /*doubleClick=*/true);
  (void)EditorShellTestAccess::FlushQueuedMutationAndRefreshOverlay(shell);

  ASSERT_TRUE(EditorShellTestAccess::App(shell).selectedElement().has_value());
  const std::string_view source = EditorShellTestAccess::App(shell).document().document().source();
  EXPECT_NE(source.find(R"(x="24")"), std::string_view::npos);
  EXPECT_NE(source.find(R"(y="34")"), std::string_view::npos);
  EXPECT_NE(source.find(R"(<text)"), std::string_view::npos);
  EXPECT_TRUE(EditorShellTestAccess::ActiveToolIsText(shell));
}

TEST(EditorShellTest, RenderPanePenToolClickDragAndCommitOpenPath) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kInitialSvg, "initial.svg"));
  ASSERT_TRUE(shell.valid());
  EditorShellTestAccess::ConfigureViewport(shell, Box2d::FromXYWH(0.0, 0.0, 120.0, 80.0));

  DriveGlobalShortcut(shell, {ImGuiKey_P});
  ASSERT_TRUE(EditorShellTestAccess::ActiveToolIsPen(shell));

  EditorShellTestAccess::BufferPendingClick(shell, Vector2d(12.0, 18.0));
  RenderPaneMouseFrame(window, shell, Vector2d(18.0, 24.0), /*mouseDown=*/false);
  EXPECT_TRUE(EditorShellTestAccess::PenToolIsDrafting(shell));
  EXPECT_FALSE(EditorShellTestAccess::PenToolActivePathData(shell).empty());

  MouseModifiers constrainedClick;
  constrainedClick.shift = true;
  constrainedClick.pixelsPerDocUnit = shell.viewportForReadback().pixelsPerDocUnit();
  EditorShellTestAccess::BufferPendingClick(shell, Vector2d(42.0, 24.0), constrainedClick);
  RenderPaneMouseFrame(window, shell, Vector2d(42.0, 24.0), /*mouseDown=*/false);
  EXPECT_TRUE(EditorShellTestAccess::PenToolIsDrafting(shell));

  DriveGlobalShortcut(shell, {ImGuiKey_Enter});
  EXPECT_FALSE(EditorShellTestAccess::PenToolIsDrafting(shell));
  (void)EditorShellTestAccess::FlushQueuedMutationAndRefreshOverlay(shell);
  EXPECT_NE(EditorShellTestAccess::App(shell).document().document().source().find("<path"),
            std::string_view::npos);
}

TEST(EditorShellTest, RenderPanePenToolDragsAnchorAndCommitsOnDoubleClick) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kInitialSvg, "initial.svg"));
  ASSERT_TRUE(shell.valid());
  EditorShellTestAccess::ConfigureViewport(shell, Box2d::FromXYWH(0.0, 0.0, 120.0, 80.0));

  DriveGlobalShortcut(shell, {ImGuiKey_P});
  ASSERT_TRUE(EditorShellTestAccess::ActiveToolIsPen(shell));

  EditorShellTestAccess::BufferPendingClick(shell, Vector2d(12.0, 18.0));
  RenderPaneMouseFrame(window, shell, Vector2d(12.0, 18.0), /*mouseDown=*/true);
  ASSERT_TRUE(EditorShellTestAccess::PenToolIsDrafting(shell));
  ASSERT_TRUE(EditorShellTestAccess::PenToolIsDraggingAnchor(shell));

  RenderPaneMouseFrame(window, shell, Vector2d(22.0, 28.0), /*mouseDown=*/true);
  EXPECT_TRUE(EditorShellTestAccess::PenDragFlushedThisFrame(shell));
  EXPECT_TRUE(EditorShellTestAccess::PenToolIsDraggingAnchor(shell));

  RenderPaneMouseFrame(window, shell, Vector2d(22.0, 28.0), /*mouseDown=*/false);
  EXPECT_TRUE(EditorShellTestAccess::PenToolIsDrafting(shell));
  EXPECT_FALSE(EditorShellTestAccess::PenToolIsDraggingAnchor(shell));

  EditorShellTestAccess::BufferPendingClick(shell, Vector2d(42.0, 24.0));
  RenderPaneMouseFrame(window, shell, Vector2d(42.0, 24.0), /*mouseDown=*/false);
  ASSERT_TRUE(EditorShellTestAccess::PenToolIsDrafting(shell));

  RenderPaneMouseFrame(window, shell, Vector2d(42.0, 24.0), /*mouseDown=*/true,
                       Vector2d(20.0, 30.0), Vector2d(400.0, 260.0),
                       /*shift=*/false, /*option=*/false, /*command=*/false,
                       /*doubleClick=*/true);
  EXPECT_FALSE(EditorShellTestAccess::PenToolIsDrafting(shell));
  EXPECT_NE(EditorShellTestAccess::App(shell).document().document().source().find("<path"),
            std::string_view::npos);
}

TEST(EditorShellTest, GlobalShortcutDeleteWhilePenDraftingRemovesAnchorBeforeCanvasDelete) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kInitialSvg, "initial.svg"));
  ASSERT_TRUE(shell.valid());

  DriveGlobalShortcut(shell, {ImGuiKey_P});
  ASSERT_TRUE(EditorShellTestAccess::ActiveToolIsPen(shell));

  shell.queueDocumentSpaceReplayInputForTesting(EditorShellDocumentReplayInput{
      .documentPoint = Vector2d(12.0, 18.0),
      .leftMouseDown = true,
      .leftMousePressed = true,
  });
  EditorShellTestAccess::ApplyPendingDocumentSpaceReplayInput(shell);
  shell.queueDocumentSpaceReplayInputForTesting(EditorShellDocumentReplayInput{
      .documentPoint = Vector2d(12.0, 18.0),
      .leftMouseReleased = true,
  });
  EditorShellTestAccess::ApplyPendingDocumentSpaceReplayInput(shell);
  ASSERT_TRUE(EditorShellTestAccess::PenToolIsDrafting(shell));

  DriveGlobalShortcut(shell, {ImGuiKey_Delete});

  EXPECT_TRUE(EditorShellTestAccess::ActiveToolIsPen(shell));
  EXPECT_FALSE(EditorShellTestAccess::PenToolIsDrafting(shell));
  EXPECT_TRUE(EditorShellTestAccess::App(shell).hasDocument());
}

TEST(EditorShellTest, StructuredCssGutterMovesANonAdjacentRuleAndUndoRestoresSource) {
  constexpr std::string_view authored = R"svg(<svg xmlns="http://www.w3.org/2000/svg">
<style>
rect {fill:red;}
/* keep */
circle {fill:blue;}
ellipse {fill:green;}
</style>
</svg>)svg";
  gui::EditorWindow window = MakeHiddenWindow();
  ASSERT_THAT(window.valid(), testing::IsTrue());
  EditorShell shell(window, OptionsWithSource(authored, "rules.svg"));
  ASSERT_THAT(shell.valid(), testing::IsTrue());
  EditorShellTestAccess::SetSourcePaneVisible(shell, true);
  EditorShellTestAccess::SetSourceFocusMode(shell, false);
  TextEditor& source = EditorShellTestAccess::Source(shell);
  source.setWordWrapEnabled(false);
  const auto original = source.getText();
  ImGuiIO& io = ImGui::GetIO();
  io.ConfigInputTrickleEventQueue = false;
  const auto frame = [&](const ImVec2& mouse, bool down) {
    io.AddMousePosEvent(mouse.x, mouse.y);
    io.AddMouseButtonEvent(0, down);
    window.beginFrame();
    EditorShellTestAccess::RenderSourcePane(shell, 0.0f, 400.0f, 500.0f, window.editorFonts().code);
    window.endFrame();
  };
  frame({10.0f, 10.0f}, false);
  ASSERT_NE(FindSourceEditorWindow(), nullptr);
  const auto from = EditorShellTestAccess::SourceLinePoint(shell, 2, /*gutter=*/true);
  const auto to = EditorShellTestAccess::SourceLinePoint(shell, 5, /*gutter=*/false);
  frame(from, false);
  frame(from, true);
  frame(to, true);
  frame(to, false);
  frame(to, false);
  EXPECT_THAT(source.getText(),
              testing::HasSubstr(
                  "/* keep */\ncircle {fill:blue;}\nellipse {fill:green;}\nrect {fill:red;}"));
  EXPECT_TRUE(EditorShellTestAccess::App(shell).canUndo());
  EditorShellTestAccess::UndoStructuredCss(shell);
  frame(to, false);
  EXPECT_EQ(source.getText(), original);
  EXPECT_FALSE(source.canUndo());
}

namespace {

ImVec2 RenderStructuredCssInspectorFrame(gui::EditorWindow& window, EditorShell& shell,
                                         ImVec2 mouse, bool pressed) {
  ImGuiIO& io = ImGui::GetIO();
  io.AddMousePosEvent(mouse.x, mouse.y);
  io.AddMouseButtonEvent(0, pressed);
  window.beginFrame();
  ImGui::SetNextWindowPos({20.0f, 20.0f}, ImGuiCond_Always);
  ImGui::SetNextWindowSize({220.0f, 100.0f}, ImGuiCond_Always);
  ImGui::Begin("Structured CSS inspector fixture", nullptr,
               ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings);
  EditorShellTestAccess::RenderStructuredCssInspector(shell);
  const ImVec2 min = ImGui::GetItemRectMin();
  const ImVec2 max = ImGui::GetItemRectMax();
  ImGui::End();
  window.endFrame();
  return {(min.x + max.x) * 0.5f, (min.y + max.y) * 0.5f};
}

std::optional<ImVec2> FindInspectorMenuItem(gui::EditorWindow& window, EditorShell& shell,
                                            const char* label) {
  const ImGuiContext& context = *ImGui::GetCurrentContext();
  if (context.OpenPopupStack.empty() || context.OpenPopupStack.back().Window == nullptr) {
    ADD_FAILURE() << "The CSS source button did not open an Inspector popup";
    return std::nullopt;
  }
  ImGuiWindow* popup = context.OpenPopupStack.back().Window;
  const ImGuiID item = ImHashStr("", 0, popup->GetID(label));
  const auto rect = popup->InnerRect;
  const float x = rect.Min.x + rect.GetWidth() / 3.0f;
  for (float y = rect.Min.y + 1.0f; y < rect.Max.y; y += 2.0f) {
    const ImVec2 pointer{x, y};
    std::ignore = RenderStructuredCssInspectorFrame(window, shell, pointer, false);
    if (context.HoveredId == item) {
      return pointer;
    }
  }
  ADD_FAILURE() << "Inspector menu item was not hoverable: " << label << " in " << rect.GetWidth()
                << " x " << rect.GetHeight() << " popup";
  return std::nullopt;
}

void ClickStructuredCssInspectorItem(gui::EditorWindow& window, EditorShell& shell,
                                     const char* item) {
  const ImVec2 button = RenderStructuredCssInspectorFrame(window, shell, {5.0f, 5.0f}, false);
  std::ignore = RenderStructuredCssInspectorFrame(window, shell, button, false);
  std::ignore = RenderStructuredCssInspectorFrame(window, shell, button, true);
  for (int i = 0; i < 4; ++i) {
    std::ignore = RenderStructuredCssInspectorFrame(window, shell, button, false);
  }
  const auto position = FindInspectorMenuItem(window, shell, item);
  ASSERT_THAT(position, testing::Optional(testing::_)) << item;
  std::ignore = RenderStructuredCssInspectorFrame(window, shell, *position, true);
  std::ignore = RenderStructuredCssInspectorFrame(window, shell, *position, false);
}

}  // namespace

TEST(EditorShellTest, StructuredCssInspectorClickMovesEncodedRuleAndUndoRestoresPaint) {
  constexpr std::string_view authored =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="30" height="30">
<style>
rect { --label:'A &amp; B'; fill:red; }
/* separator */
rect { fill:blue; }
</style>
<rect id="target" width="30" height="30"/>
</svg>)svg";
  gui::EditorWindow window = MakeHiddenWindow();
  ASSERT_THAT(window.valid(), testing::IsTrue());
  EditorShell shell(window, OptionsWithSource(authored, "rules.svg"));
  ASSERT_THAT(shell.valid(), testing::IsTrue());
  ImGui::GetIO().ConfigInputTrickleEventQueue = false;
  TextEditor& source = EditorShellTestAccess::Source(shell);
  EXPECT_FALSE(EditorShellTestAccess::SourcePaneVisible(shell));
  const std::string original = source.getText();
  source.setCursorPosition(source.getCoordinatesAtByteOffset(original.find("rect { --label")));
  ClickStructuredCssInspectorItem(window, shell, "Mark CSS item to move");
  source.setCursorPosition(source.getCoordinatesAtByteOffset(original.find("rect { fill:blue")));
  ClickStructuredCssInspectorItem(window, shell, "Move marked item after");
  EXPECT_THAT(source.getText(),
              testing::HasSubstr(
                  "rect { fill:blue; }\n/* separator */\nrect { --label:'A &amp; B'; fill:red; }"));

  auto& app = EditorShellTestAccess::App(shell);
  EXPECT_FALSE(EditorShellTestAccess::SourcePaneVisible(shell));
  ASSERT_EQ(app.document().document().source(), source.getText());
  const auto target = app.document().document().querySelector("#target");
  ASSERT_THAT(target, testing::Optional(testing::_));
  EXPECT_THAT(target->getComputedStyle().fill.get(),
              testing::Optional(svg::PaintServer::Solid(css::Color(css::RGBA(255, 0, 0, 255)))));
  RunShellFrame(window, shell);
  ASSERT_TRUE(tests::WaitForNoRenderInFlight(shell.renderWorkerForReplay()));
  RunShellFrame(window, shell);
  EXPECT_EQ(EditorShellTestAccess::DisplayedDocVersion(shell),
            app.document().currentFrameVersion());

  EditorShellTestAccess::UndoStructuredCss(shell);
  EXPECT_EQ(source.getText(), original);
  EXPECT_EQ(app.document().document().source(), original);
  EXPECT_FALSE(source.canUndo());
  const auto restored = app.document().document().querySelector("#target");
  ASSERT_THAT(restored, testing::Optional(testing::_));
  EXPECT_THAT(restored->getComputedStyle().fill.get(),
              testing::Optional(svg::PaintServer::Solid(css::Color(css::RGBA(0, 0, 255, 255)))));
}

TEST(EditorShellTest, SourceFontShortcutsResizeTextAndPreserveCanvasZoomAndSelection) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kInitialSvg, "initial.svg"));
  ASSERT_TRUE(shell.valid());
  ImGui::GetIO().ConfigInputTrickleEventQueue = false;
  EditorShellTestAccess::SetSourcePaneVisible(shell, true);
  EditorShellTestAccess::SetSourceFocusMode(shell, false);
  TextEditor& source = EditorShellTestAccess::Source(shell);
  source.setWordWrapEnabled(false);
  source.selectAndFocus({1, 0}, {1, 4});
  const auto drawSource = [&] {
    if (ImGuiWindow* sourceWindow = FindSourceEditorWindow()) {
      ImGui::FocusWindow(sourceWindow);
    }
    EditorShellTestAccess::RenderSourcePane(shell, 0.0f, 400.0f, 500.0f, window.editorFonts().code);
  };
  const auto renderSource = [&] {
    window.beginFrame();
    drawSource();
    window.endFrame();
    return SourceEditorContentHeight();
  };
  renderSource();
  ASSERT_NE(FindSourceEditorWindow(), nullptr);
  ImGui::FocusWindow(FindSourceEditorWindow());
  const float originalHeight = renderSource();
  ASSERT_GT(originalHeight, 0.0f);
  ASSERT_TRUE(source.isFocused());
  const std::string selectedText = source.getSelectedText();
  ASSERT_FALSE(selectedText.empty());
  const double canvasZoom = shell.viewportForReadback().zoom;

  DriveGlobalShortcut(shell, {ImGuiKey_Equal}, false, true, true, false, drawSource);
  const float enlargedHeight = renderSource();
  EXPECT_GT(enlargedHeight, originalHeight);
  EXPECT_DOUBLE_EQ(shell.viewportForReadback().zoom, canvasZoom);
  EXPECT_EQ(source.getSelectedText(), selectedText);

  DriveGlobalShortcut(shell, {ImGuiKey_Minus}, false, false, true, false, drawSource);
  EXPECT_NEAR(renderSource(), originalHeight, 0.01f);
  DriveGlobalShortcut(shell, {ImGuiKey_KeypadSubtract}, true, false, false, false, drawSource);
  EXPECT_LT(renderSource(), originalHeight);
  DriveGlobalShortcut(shell, {ImGuiKey_0}, false, false, true, false, drawSource);
  EXPECT_NEAR(renderSource(), originalHeight, 0.01f);
  DriveGlobalShortcut(shell, {ImGuiKey_KeypadAdd}, true, false, false, false, drawSource);
  EXPECT_GT(renderSource(), originalHeight);
  DriveGlobalShortcut(shell, {ImGuiKey_0}, true, false, false, false, drawSource);
  EXPECT_NEAR(renderSource(), originalHeight, 0.01f);
  EXPECT_DOUBLE_EQ(shell.viewportForReadback().zoom, canvasZoom);
  EXPECT_EQ(source.getSelectedText(), selectedText);
}

TEST(EditorShellTest, SourceFontMenuActionsResizeTextClampAndReset) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kInitialSvg, "initial.svg"));
  ASSERT_TRUE(shell.valid());
  EditorShellTestAccess::SetSourcePaneVisible(shell, true);
  EditorShellTestAccess::SetSourceFocusMode(shell, false);
  TextEditor& source = EditorShellTestAccess::Source(shell);
  source.setWordWrapEnabled(false);
  const auto renderSource = [&] {
    window.beginFrame();
    EditorShellTestAccess::RenderSourcePane(shell, 0.0f, 400.0f, 500.0f, window.editorFonts().code);
    window.endFrame();
    return SourceEditorContentHeight();
  };
  const float originalHeight = renderSource();
  const double canvasZoom = shell.viewportForReadback().zoom;
  MenuBarActions actions;
  actions.increaseSourceFontSize = true;
  for (int i = 0; i < 30; ++i) {
    EditorShellTestAccess::ApplyMenuActions(shell, actions);
  }
  EXPECT_NEAR(renderSource(), originalHeight * 3.0f, 0.01f);
  actions = {};
  actions.decreaseSourceFontSize = true;
  for (int i = 0; i < 30; ++i) {
    EditorShellTestAccess::ApplyMenuActions(shell, actions);
  }
  EXPECT_NEAR(renderSource(), originalHeight * 0.5f, 0.01f);
  actions = {};
  actions.resetSourceFontSize = true;
  EditorShellTestAccess::ApplyMenuActions(shell, actions);
  EXPECT_NEAR(renderSource(), originalHeight, 0.01f);
  EXPECT_DOUBLE_EQ(shell.viewportForReadback().zoom, canvasZoom);
  EXPECT_FLOAT_EQ(window.editorFonts().code->Scale, 1.0f);
}

MATCHER_P(LiesWithin, outer, "lies within " + testing::PrintToString(outer)) {
  constexpr double kTolerance = 1e-6;
  return arg.topLeft.x >= outer.topLeft.x - kTolerance &&
         arg.topLeft.y >= outer.topLeft.y - kTolerance &&
         arg.bottomRight.x <= outer.bottomRight.x + kTolerance &&
         arg.bottomRight.y <= outer.bottomRight.y + kTolerance;
}

/// Screen rectangle of the render pane.
Box2d PaneScreenRect(const ViewportState& viewport) {
  return Box2d(viewport.paneOrigin, viewport.paneOrigin + viewport.paneSize);
}

/// Open \p source in a 1280x700 editor, a typical laptop window, and run frames
/// until the shell latches the document's initial view.
/// @return False when the initial view never latched.
bool OpenAndLatchInitialView(gui::EditorWindow& window, EditorShell& shell) {
  for (const tests::HangGuard guard;
       !EditorShellTestAccess::ViewportInitialized(shell) && guard.active();) {
    RunShellFrame(window, shell);
  }
  return EditorShellTestAccess::ViewportInitialized(shell);
}

gui::EditorWindow MakeQaSizedWindow() {
  return gui::EditorWindow(
      TestWindowOptions({.title = "Zoom to fit", .initialWidth = 1280, .initialHeight = 700}, 1.0));
}

constexpr std::string_view kSmallArtboardSvg = R"svg(
  <svg xmlns="http://www.w3.org/2000/svg" width="200" height="100">
    <rect width="200" height="100" fill="#2f6fed"/>
  </svg>)svg";

TEST(EditorShellTest, DocumentLargerThanTheCanvasOpensFittedToIt) {
  gui::EditorWindow window = MakeQaSizedWindow();
  ASSERT_TRUE(window.valid());
  const EditorSample* splash = FindEditorSample("geode-splash");
  ASSERT_NE(splash, nullptr);
  EditorShell shell(window, OptionsWithSource(splash->source, "geode_splash.svg"));
  ASSERT_TRUE(OpenAndLatchInitialView(window, shell));

  const ViewportState& viewport = shell.viewportForReadback();
  const Box2d artboard = viewport.imageScreenRect();
  const Box2d pane = PaneScreenRect(viewport);
  EXPECT_THAT(viewport.zoom, testing::Lt(1.0));
  EXPECT_THAT(artboard, LiesWithin(pane)) << "the artboard opened cropped";
  EXPECT_THAT(artboard.topLeft.y,
              testing::Ge(EditorShellTestAccess::ToolPaletteRect(shell).bottomRight.y))
      << "the tool palette covers the top of the fitted artboard";
  EXPECT_THAT(std::max(artboard.width() / pane.width(), artboard.height() / pane.height()),
              testing::Gt(0.75))
      << "a fitted artboard fills the canvas on its limiting axis";
}

/// Press Cmd (Ctrl) plus \p key through real shell frames, as the keyboard delivers it.
void PressCommandShortcutInFrames(gui::EditorWindow& window, EditorShell& shell, ImGuiKey key) {
  ImGuiIO& io = ImGui::GetIO();
  io.AddKeyEvent(ImGuiMod_Ctrl, true);
  io.AddKeyEvent(key, true);
  RunShellFrame(window, shell);
  io.AddKeyEvent(key, false);
  io.AddKeyEvent(ImGuiMod_Ctrl, false);
  RunShellFrame(window, shell);
}

TEST(EditorShellTest, ZoomToFitMatchesTheViewALargeDocumentOpensIn) {
  gui::EditorWindow window = MakeQaSizedWindow();
  ASSERT_TRUE(window.valid());
  const EditorSample* splash = FindEditorSample("geode-splash");
  ASSERT_NE(splash, nullptr);
  EditorShell shell(window, OptionsWithSource(splash->source, "geode_splash.svg"));
  ASSERT_TRUE(OpenAndLatchInitialView(window, shell));
  RunShellFrame(window, shell);
  const ViewportState opened = shell.viewportForReadback();
  ASSERT_THAT(opened.zoom, testing::Lt(1.0));

  PressCommandShortcutInFrames(window, shell, ImGuiKey_1);
  ASSERT_DOUBLE_EQ(shell.viewportForReadback().zoom, 1.0);
  PressCommandShortcutInFrames(window, shell, ImGuiKey_0);
  const ViewportState fitted = shell.viewportForReadback();
  EXPECT_DOUBLE_EQ(fitted.zoom, opened.zoom);
  EXPECT_EQ(fitted.imageScreenRect(), opened.imageScreenRect());
}

TEST(EditorShellTest, DocumentThatFitsOpensAtActualSize) {
  gui::EditorWindow window = MakeQaSizedWindow();
  ASSERT_TRUE(window.valid());
  EditorShell shell(window, OptionsWithSource(kSmallArtboardSvg));
  ASSERT_TRUE(OpenAndLatchInitialView(window, shell));
  EXPECT_DOUBLE_EQ(shell.viewportForReadback().zoom, 1.0);
}

TEST(EditorShellTest, ZoomToFitAndActualSizeShortcuts) {
  gui::EditorWindow window = MakeQaSizedWindow();
  ASSERT_TRUE(window.valid());
  EditorShell shell(window, OptionsWithSource(kSmallArtboardSvg));
  ASSERT_TRUE(OpenAndLatchInitialView(window, shell));
  const Box2d pane = PaneScreenRect(shell.viewportForReadback());

  DriveGlobalShortcut(shell, {ImGuiKey_0}, /*ctrl=*/true);
  RunShellFrame(window, shell);
  const ViewportState fitted = shell.viewportForReadback();
  EXPECT_THAT(fitted.zoom, testing::Gt(2.0)) << "Cmd+0 must enlarge a small artboard to fit";
  EXPECT_THAT(fitted.imageScreenRect(), LiesWithin(pane));

  EditorShellTestAccess::ClearRequestRenderAtEndOfFrame(shell);
  DriveGlobalShortcut(shell, {ImGuiKey_1}, /*ctrl=*/true);
  EXPECT_TRUE(EditorShellTestAccess::RequestRenderAtEndOfFrame(shell));
  EXPECT_DOUBLE_EQ(shell.viewportForReadback().zoom, 1.0);
}

TEST(EditorShellTest, CanvasZoomControlClickPreservesLegacyReplayBehavior) {
  for (const bool legacy : {true, false}) {
    SCOPED_TRACE(legacy ? "legacy recording" : "current editor");
    gui::EditorWindow window = MakeQaSizedWindow();
    ASSERT_TRUE(window.valid());
    EditorShellOptions options = OptionsWithSource(kSmallArtboardSvg);
    options.useLegacyCanvasZoomControls = legacy;
    EditorShell shell(window, options);
    ASSERT_TRUE(OpenAndLatchInitialView(window, shell));
    PressCommandShortcutInFrames(window, shell, ImGuiKey_Equal);
    const double zoomed = shell.viewportForReadback().zoom;
    ASSERT_THAT(zoomed, testing::Gt(1.0));
    const Box2d control = EditorShellTestAccess::CanvasZoomControlRect(shell);
    const Vector2d center = (control.topLeft + control.bottomRight) * 0.5;
    ImGuiIO& io = ImGui::GetIO();
    io.AddMousePosEvent(static_cast<float>(center.x), static_cast<float>(center.y));
    RunShellFrame(window, shell);
    io.AddMouseButtonEvent(0, true);
    RunShellFrame(window, shell);
    io.AddMouseButtonEvent(0, false);
    RunShellFrame(window, shell);

    EXPECT_DOUBLE_EQ(shell.viewportForReadback().zoom, legacy ? 1.0 : zoomed);
    EXPECT_EQ(!ImGui::GetCurrentContext()->OpenPopupStack.empty(), !legacy);
  }
}

TEST(EditorShellTest, GlobalShortcutsSwitchToolsZoomAndSourceFocus) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kInitialSvg, "initial.svg"));
  ASSERT_TRUE(shell.valid());
  EditorShellTestAccess::ConfigureViewport(shell, Box2d::FromXYWH(0.0, 0.0, 120.0, 80.0));

  EXPECT_TRUE(EditorShellTestAccess::ActiveToolIsSelect(shell));
  DriveGlobalShortcut(shell, {ImGuiKey_P});
  EXPECT_TRUE(EditorShellTestAccess::ActiveToolIsPen(shell));
  DriveGlobalShortcut(shell, {ImGuiKey_T});
  EXPECT_TRUE(EditorShellTestAccess::ActiveToolIsText(shell));
  DriveGlobalShortcut(shell, {ImGuiKey_Escape});
  EXPECT_TRUE(EditorShellTestAccess::ActiveToolIsSelect(shell));
  DriveGlobalShortcut(shell, {ImGuiKey_P});
  EXPECT_TRUE(EditorShellTestAccess::ActiveToolIsPen(shell));
  DriveGlobalShortcut(shell, {ImGuiKey_V});
  EXPECT_TRUE(EditorShellTestAccess::ActiveToolIsSelect(shell));

  const bool sourceFocusBefore = EditorShellTestAccess::SourceFocusMode(shell);
  DriveGlobalShortcut(shell, {ImGuiKey_Enter}, /*ctrl=*/true);
  EXPECT_NE(EditorShellTestAccess::SourceFocusMode(shell), sourceFocusBefore);

  EditorShellTestAccess::ClearRequestRenderAtEndOfFrame(shell);
  DriveGlobalShortcut(shell, {ImGuiKey_Equal}, /*ctrl=*/true);
  EXPECT_TRUE(EditorShellTestAccess::RequestRenderAtEndOfFrame(shell));

  EditorShellTestAccess::ClearRequestRenderAtEndOfFrame(shell);
  DriveGlobalShortcut(shell, {ImGuiKey_Minus}, /*ctrl=*/true);
  EXPECT_TRUE(EditorShellTestAccess::RequestRenderAtEndOfFrame(shell));

  DriveGlobalShortcut(shell, {ImGuiKey_Equal}, /*ctrl=*/true);
  EditorShellTestAccess::ClearRequestRenderAtEndOfFrame(shell);
  DriveGlobalShortcut(shell, {ImGuiKey_0}, /*ctrl=*/true);
  EXPECT_TRUE(EditorShellTestAccess::RequestRenderAtEndOfFrame(shell));

  EditorShellTestAccess::ClearRequestRenderAtEndOfFrame(shell);
  DriveGlobalShortcut(shell, {ImGuiKey_KeypadAdd}, /*ctrl=*/true);
  EXPECT_TRUE(EditorShellTestAccess::RequestRenderAtEndOfFrame(shell));

  EditorShellTestAccess::ClearRequestRenderAtEndOfFrame(shell);
  DriveGlobalShortcut(shell, {ImGuiKey_KeypadSubtract}, /*ctrl=*/true);
  EXPECT_TRUE(EditorShellTestAccess::RequestRenderAtEndOfFrame(shell));

  const bool sourceFocusBeforeKeypadEnter = EditorShellTestAccess::SourceFocusMode(shell);
  DriveGlobalShortcut(shell, {ImGuiKey_KeypadEnter}, /*ctrl=*/true);
  EXPECT_NE(EditorShellTestAccess::SourceFocusMode(shell), sourceFocusBeforeKeypadEnter);
}

TEST(EditorShellTest, EscapeExitsGroupEditEvenWhenSelectionIsActive) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  constexpr std::string_view kGroupSvg =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="120" height="120">
        <g id="scope"><rect id="leaf" x="10" y="10" width="40" height="40"/></g>
      </svg>)svg";
  EditorShell shell(window, OptionsWithSource(kGroupSvg, "group.svg"));
  ASSERT_TRUE(shell.valid());
  EditorApp& app = EditorShellTestAccess::App(shell);
  const svg::SVGElement scope = *app.document().document().querySelector("#scope");
  const svg::SVGElement leaf = *app.document().document().querySelector("#leaf");
  ASSERT_TRUE(app.enterGroupEdit(scope));
  app.setSelection(leaf);
  ASSERT_TRUE(app.hasSelection());

  DriveGlobalShortcut(shell, {ImGuiKey_Escape});

  EXPECT_FALSE(app.editingScope().has_value());
  EXPECT_EQ(app.selectedElement(), std::optional<svg::SVGElement>(scope));
}

TEST(EditorShellTest, EditingScopeBreadcrumbMouseClicksExitOneNestedLevelAtATime) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }
  constexpr std::string_view kNestedSvg =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="120" height="120">
        <g id="outer"><g id="inner"><rect id="leaf" width="40" height="40"/></g></g>
      </svg>)svg";
  EditorShell shell(window, OptionsWithSource(kNestedSvg, "nested.svg"));
  ASSERT_TRUE(shell.valid());
  EditorApp& app = EditorShellTestAccess::App(shell);
  const auto outer = app.document().document().querySelector("#outer");
  const auto inner = app.document().document().querySelector("#inner");
  const auto leaf = app.document().document().querySelector("#leaf");
  ASSERT_TRUE(outer.has_value());
  ASSERT_TRUE(inner.has_value());
  ASSERT_TRUE(leaf.has_value());
  EditorShellTestAccess::ConfigureViewport(shell, Box2d::FromXYWH(0.0, 0.0, 120.0, 120.0));
  const std::string originalSource = EditorShellTestAccess::Source(shell).getText();
  const auto generation = app.document().documentGeneration();
  EXPECT_FALSE(RenderEditingScopeBreadcrumbFrame(window, shell, "unused").has_value());
  ASSERT_TRUE(app.enterGroupEdit(*outer));
  ASSERT_TRUE(app.enterGroupEdit(*inner));
  app.setSelection(*leaf);

  const auto innerItem =
      RenderEditingScopeBreadcrumbFrame(window, shell, "<  Group  /  inner###exit_group_edit");
  ASSERT_TRUE(innerItem.has_value());
  EXPECT_EQ(innerItem->id, innerItem->expectedLabelId);
  const ImVec2 innerCenter = innerItem->rect.GetCenter();
  const auto hovered = RenderEditingScopeBreadcrumbFrame(
      window, shell, "<  Group  /  inner###exit_group_edit", innerCenter);
  ASSERT_TRUE(hovered.has_value());
  EXPECT_TRUE(hovered->hovered);
  RenderEditingScopeBreadcrumbFrame(window, shell, "<  Group  /  inner###exit_group_edit",
                                    innerCenter,
                                    /*mouseDown=*/true);
  EXPECT_THAT(app.editingScope(), testing::Optional(*inner));
  RenderEditingScopeBreadcrumbFrame(window, shell, "<  Group  /  inner###exit_group_edit",
                                    innerCenter);
  EXPECT_THAT(app.editingScope(), testing::Optional(*outer));
  EXPECT_THAT(app.selectedElement(), testing::Optional(*inner));
  EXPECT_EQ(EditorShellTestAccess::Source(shell).getText(), originalSource);

  const auto outerItem =
      RenderEditingScopeBreadcrumbFrame(window, shell, "<  Group  /  outer###exit_group_edit");
  ASSERT_TRUE(outerItem.has_value());
  EXPECT_EQ(outerItem->id, outerItem->expectedLabelId);
  const ImVec2 outerCenter = outerItem->rect.GetCenter();
  RenderEditingScopeBreadcrumbFrame(window, shell, "<  Group  /  outer###exit_group_edit",
                                    outerCenter);
  RenderEditingScopeBreadcrumbFrame(window, shell, "<  Group  /  outer###exit_group_edit",
                                    outerCenter,
                                    /*mouseDown=*/true);
  RenderEditingScopeBreadcrumbFrame(window, shell, "<  Group  /  outer###exit_group_edit",
                                    outerCenter);
  EXPECT_FALSE(app.editingScope().has_value());
  EXPECT_THAT(app.selectedElement(), testing::Optional(*outer));
  EXPECT_FALSE(RenderEditingScopeBreadcrumbFrame(window, shell, "unused").has_value());
  EXPECT_EQ(EditorShellTestAccess::Source(shell).getText(), originalSource);
  EXPECT_EQ(app.document().document().source(), originalSource);
  EXPECT_EQ(app.document().documentGeneration(), generation);
  EXPECT_THAT(inner->parentElement(), testing::Optional(*outer));
  EXPECT_THAT(leaf->parentElement(), testing::Optional(*inner));
}

TEST(EditorShellTest, EditingScopeBreadcrumbAnonymousGroupUsesClickableFallbackLabel) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }
  constexpr std::string_view kAnonymousSvg =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="120" height="120">
        <g><rect id="leaf" width="40" height="40"/></g>
      </svg>)svg";
  EditorShell shell(window, OptionsWithSource(kAnonymousSvg, "anonymous.svg"));
  ASSERT_TRUE(shell.valid());
  EditorApp& app = EditorShellTestAccess::App(shell);
  const auto leaf = app.document().document().querySelector("#leaf");
  ASSERT_TRUE(leaf.has_value());
  const auto group = leaf->parentElement();
  ASSERT_TRUE(group.has_value());
  ASSERT_TRUE(group->id().empty());
  ASSERT_TRUE(app.enterGroupEdit(*group));
  app.setSelection(*leaf);
  EditorShellTestAccess::ConfigureViewport(shell, Box2d::FromXYWH(0.0, 0.0, 120.0, 120.0));
  const std::string originalSource = EditorShellTestAccess::Source(shell).getText();

  const auto item = RenderEditingScopeBreadcrumbFrame(window, shell, "<  Group###exit_group_edit");
  ASSERT_TRUE(item.has_value());
  EXPECT_EQ(item->id, item->expectedLabelId);
  const ImVec2 center = item->rect.GetCenter();
  RenderEditingScopeBreadcrumbFrame(window, shell, "<  Group###exit_group_edit", center);
  RenderEditingScopeBreadcrumbFrame(window, shell, "<  Group###exit_group_edit", center,
                                    /*mouseDown=*/true);
  RenderEditingScopeBreadcrumbFrame(window, shell, "<  Group###exit_group_edit", center);
  EXPECT_FALSE(app.editingScope().has_value());
  EXPECT_THAT(app.selectedElement(), testing::Optional(*group));
  EXPECT_EQ(EditorShellTestAccess::Source(shell).getText(), originalSource);
  EXPECT_EQ(app.document().document().source(), originalSource);
  EXPECT_THAT(leaf->parentElement(), testing::Optional(*group));
}

TEST(EditorShellTest, EditingScopeBreadcrumbOutsideClickPreservesScopeAndSelection) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }
  constexpr std::string_view kGroupSvg =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="120" height="120">
        <g id="scope"><rect id="leaf" width="40" height="40"/></g>
      </svg>)svg";
  EditorShell shell(window, OptionsWithSource(kGroupSvg, "outside.svg"));
  ASSERT_TRUE(shell.valid());
  EditorApp& app = EditorShellTestAccess::App(shell);
  const auto scope = app.document().document().querySelector("#scope");
  const auto leaf = app.document().document().querySelector("#leaf");
  ASSERT_TRUE(scope.has_value());
  ASSERT_TRUE(leaf.has_value());
  ASSERT_TRUE(app.enterGroupEdit(*scope));
  app.setSelection(*leaf);
  EditorShellTestAccess::ConfigureViewport(shell, Box2d::FromXYWH(0.0, 0.0, 120.0, 120.0));
  const std::string originalSource = EditorShellTestAccess::Source(shell).getText();

  const auto item =
      RenderEditingScopeBreadcrumbFrame(window, shell, "<  Group  /  scope###exit_group_edit");
  ASSERT_TRUE(item.has_value());
  const ImVec2 outside = item->rect.Max + ImVec2(20.0f, 20.0f);
  const auto hovered = RenderEditingScopeBreadcrumbFrame(
      window, shell, "<  Group  /  scope###exit_group_edit", outside);
  ASSERT_TRUE(hovered.has_value());
  EXPECT_FALSE(hovered->hovered);
  RenderEditingScopeBreadcrumbFrame(window, shell, "<  Group  /  scope###exit_group_edit", outside,
                                    /*mouseDown=*/true);
  RenderEditingScopeBreadcrumbFrame(window, shell, "<  Group  /  scope###exit_group_edit", outside);
  EXPECT_THAT(app.editingScope(), testing::Optional(*scope));
  EXPECT_THAT(app.selectedElement(), testing::Optional(*leaf));
  EXPECT_EQ(EditorShellTestAccess::Source(shell).getText(), originalSource);
  EXPECT_EQ(app.document().document().source(), originalSource);
}

TEST(EditorShellTest, GlobalShortcutsRouteFileDialogsSaveAndQuit) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  const std::filesystem::path savePath = TempPathForTest("shortcut_save.svg");
  std::filesystem::remove(savePath);
  EditorShell shell(window, OptionsWithSource(kInitialSvg, savePath.string()));
  ASSERT_TRUE(shell.valid());

  DriveGlobalShortcut(shell, {ImGuiKey_O}, /*ctrl=*/true);
  EXPECT_TRUE(EditorShellTestAccess::OpenFileModalRequested(shell));

  DriveGlobalShortcut(shell, {ImGuiKey_S}, /*ctrl=*/true);
  ASSERT_TRUE(std::filesystem::exists(savePath));
  EXPECT_NE(ReadTextFile(savePath).find("target"), std::string::npos);

  DriveGlobalShortcut(shell, {ImGuiKey_S}, /*ctrl=*/true, /*shift=*/true);
  EXPECT_TRUE(EditorShellTestAccess::SaveFileModalRequested(shell));

  glfwSetWindowShouldClose(window.rawHandle(), GLFW_FALSE);
  DriveGlobalShortcut(shell, {ImGuiKey_Q}, /*ctrl=*/true);
  EXPECT_NE(glfwWindowShouldClose(window.rawHandle()), 0);
}

TEST(EditorShellTest, GlobalShortcutsRouteCanvasSelectionAndShapeClipboard) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kInitialSvg, "initial.svg"));
  ASSERT_TRUE(shell.valid());
  EditorShellTestAccess::UseInMemoryShapeClipboard(shell);

  DriveGlobalShortcut(shell, {ImGuiKey_A}, /*ctrl=*/true);
  EXPECT_GT(EditorShellTestAccess::App(shell).selectedElements().size(), 1u);

  DriveGlobalShortcut(shell, {ImGuiKey_A}, /*ctrl=*/true, /*shift=*/true);
  EXPECT_FALSE(EditorShellTestAccess::App(shell).hasSelection());

  auto target = EditorShellTestAccess::App(shell).document().document().querySelector("#target");
  ASSERT_TRUE(target.has_value());
  EditorShellTestAccess::App(shell).setSelection(*target);

  DriveGlobalShortcut(shell, {ImGuiKey_C}, /*ctrl=*/true);
  ASSERT_TRUE(EditorShellTestAccess::ShapeClipboardHasText(shell));
  EXPECT_NE(EditorShellTestAccess::ShapeClipboardText(shell).find("target"), std::string::npos);

  DriveGlobalShortcut(shell, {ImGuiKey_V}, /*ctrl=*/true);
  EXPECT_TRUE(EditorShellTestAccess::FlushQueuedMutationAndRefreshOverlay(shell));
  EXPECT_NE(EditorShellTestAccess::App(shell).document().document().source().find("target_pasted"),
            std::string_view::npos);

  DriveGlobalShortcut(shell, {ImGuiKey_F}, /*ctrl=*/true);
  EXPECT_TRUE(EditorShellTestAccess::FlushQueuedMutationAndRefreshOverlay(shell));
  EXPECT_NE(EditorShellTestAccess::App(shell).document().document().source().find("target_pasted2"),
            std::string_view::npos);

  auto pasted =
      EditorShellTestAccess::App(shell).document().document().querySelector("#target_pasted");
  ASSERT_TRUE(pasted.has_value());
  EditorShellTestAccess::App(shell).setSelection(*pasted);
  DriveGlobalShortcut(shell, {ImGuiKey_X}, /*ctrl=*/true);
  EXPECT_TRUE(EditorShellTestAccess::ShapeClipboardHasText(shell));
  EXPECT_TRUE(EditorShellTestAccess::FlushQueuedMutationAndRefreshOverlay(shell));
  EXPECT_FALSE(
      EditorShellTestAccess::App(shell).document().document().querySelector("#target_pasted"));
}

TEST(EditorShellTest, GlobalShortcutsDeleteUndoRedoAndReorderSelection) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  constexpr std::string_view kStackedSvg = R"svg(
<svg xmlns="http://www.w3.org/2000/svg" width="120" height="80" viewBox="0 0 120 80">
  <rect id="back" x="0" y="0" width="10" height="10"/>
  <rect id="middle" x="20" y="0" width="10" height="10"/>
  <rect id="front" x="40" y="0" width="10" height="10"/>
</svg>
)svg";
  EditorShell shell(window, OptionsWithSource(kStackedSvg, "stacked.svg"));
  ASSERT_TRUE(shell.valid());

  auto middle = EditorShellTestAccess::App(shell).document().document().querySelector("#middle");
  ASSERT_TRUE(middle.has_value());
  EditorShellTestAccess::App(shell).setSelection(*middle);

  const std::string beforeForward(EditorShellTestAccess::App(shell).document().document().source());
  DriveGlobalShortcut(shell, {ImGuiKey_RightBracket}, /*ctrl=*/true);
  EXPECT_TRUE(EditorShellTestAccess::FlushQueuedMutationAndRefreshOverlay(shell));
  const std::string afterForward(EditorShellTestAccess::App(shell).document().document().source());
  EXPECT_NE(afterForward, beforeForward);

  DriveGlobalShortcut(shell, {ImGuiKey_LeftBracket}, /*ctrl=*/true);
  EXPECT_TRUE(EditorShellTestAccess::FlushQueuedMutationAndRefreshOverlay(shell));
  const std::string afterBackward(EditorShellTestAccess::App(shell).document().document().source());
  EXPECT_NE(afterBackward, afterForward);

  DriveGlobalShortcut(shell, {ImGuiKey_RightBracket}, /*ctrl=*/true, /*shift=*/true);
  EXPECT_TRUE(EditorShellTestAccess::FlushQueuedMutationAndRefreshOverlay(shell));
  DriveGlobalShortcut(shell, {ImGuiKey_LeftBracket}, /*ctrl=*/true, /*shift=*/true);
  EXPECT_TRUE(EditorShellTestAccess::FlushQueuedMutationAndRefreshOverlay(shell));

  middle = EditorShellTestAccess::App(shell).document().document().querySelector("#middle");
  ASSERT_TRUE(middle.has_value());
  EditorShellTestAccess::App(shell).setSelection(*middle);
  DriveGlobalShortcut(shell, {ImGuiKey_Delete});
  EXPECT_TRUE(EditorShellTestAccess::FlushQueuedMutationAndRefreshOverlay(shell));
  EXPECT_FALSE(EditorShellTestAccess::App(shell).document().document().querySelector("#middle"));

  DriveGlobalShortcut(shell, {ImGuiKey_Z}, /*ctrl=*/true);
  EXPECT_TRUE(EditorShellTestAccess::FlushQueuedMutationAndRefreshOverlay(shell));
  EXPECT_TRUE(EditorShellTestAccess::App(shell).document().document().querySelector("#middle"));

  DriveGlobalShortcut(shell, {ImGuiKey_Z}, /*ctrl=*/true, /*shift=*/true);
  EXPECT_TRUE(EditorShellTestAccess::FlushQueuedMutationAndRefreshOverlay(shell));
  EXPECT_FALSE(EditorShellTestAccess::App(shell).document().document().querySelector("#middle"));

  middle = EditorShellTestAccess::App(shell).document().document().querySelector("#front");
  ASSERT_TRUE(middle.has_value());
  EditorShellTestAccess::App(shell).setSelection(*middle);
  DriveGlobalShortcut(shell, {ImGuiKey_Backspace});
  EXPECT_TRUE(EditorShellTestAccess::FlushQueuedMutationAndRefreshOverlay(shell));
  EXPECT_FALSE(EditorShellTestAccess::App(shell).document().document().querySelector("#front"));
}

TEST(EditorShellTest, MenuActionsRouteCanvasClipboardHistorySelectionAndViewState) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kInitialSvg, "initial.svg"));
  ASSERT_TRUE(shell.valid());
  EditorShellTestAccess::ConfigureViewport(shell, Box2d::FromXYWH(0.0, 0.0, 120.0, 80.0));
  EditorShellTestAccess::UseInMemoryShapeClipboard(shell);

  auto target = EditorShellTestAccess::App(shell).document().document().querySelector("#target");
  ASSERT_TRUE(target.has_value());
  EditorShellTestAccess::App(shell).setSelection(*target);

  MenuBarActions actions;
  actions.copy = true;
  EditorShellTestAccess::ApplyMenuActions(shell, actions);
  ASSERT_TRUE(EditorShellTestAccess::ShapeClipboardHasText(shell));
  EXPECT_NE(EditorShellTestAccess::ShapeClipboardText(shell).find("target"), std::string::npos);

  actions = MenuBarActions{};
  actions.cut = true;
  EditorShellTestAccess::ApplyMenuActions(shell, actions);
  EXPECT_TRUE(EditorShellTestAccess::FlushQueuedMutationAndRefreshOverlay(shell));
  EXPECT_FALSE(EditorShellTestAccess::App(shell).document().document().querySelector("#target"));

  actions = MenuBarActions{};
  actions.undo = true;
  EditorShellTestAccess::ApplyMenuActions(shell, actions);
  EXPECT_TRUE(EditorShellTestAccess::FlushQueuedMutationAndRefreshOverlay(shell));
  EXPECT_TRUE(EditorShellTestAccess::App(shell).document().document().querySelector("#target"));

  actions = MenuBarActions{};
  actions.redo = true;
  EditorShellTestAccess::ApplyMenuActions(shell, actions);
  EXPECT_TRUE(EditorShellTestAccess::FlushQueuedMutationAndRefreshOverlay(shell));
  EXPECT_FALSE(EditorShellTestAccess::App(shell).document().document().querySelector("#target"));

  actions = MenuBarActions{};
  actions.revertFile = true;
  EditorShellTestAccess::ApplyMenuActions(shell, actions);
  EXPECT_TRUE(EditorShellTestAccess::App(shell).document().document().querySelector("#target"));

  actions = MenuBarActions{};
  actions.paste = true;
  EditorShellTestAccess::ApplyMenuActions(shell, actions);
  EXPECT_TRUE(EditorShellTestAccess::FlushQueuedMutationAndRefreshOverlay(shell));
  EXPECT_TRUE(
      EditorShellTestAccess::App(shell).document().document().querySelector("#target_pasted"));

  actions = MenuBarActions{};
  actions.pasteInFront = true;
  EditorShellTestAccess::ApplyMenuActions(shell, actions);
  EXPECT_TRUE(EditorShellTestAccess::FlushQueuedMutationAndRefreshOverlay(shell));
  EXPECT_TRUE(
      EditorShellTestAccess::App(shell).document().document().querySelector("#target_pasted2"));

  actions = MenuBarActions{};
  actions.selectAllCanvas = true;
  EditorShellTestAccess::ApplyMenuActions(shell, actions);
  EXPECT_GT(EditorShellTestAccess::App(shell).selectedElements().size(), 1u);

  actions = MenuBarActions{};
  actions.deselectAllCanvas = true;
  EditorShellTestAccess::ApplyMenuActions(shell, actions);
  EXPECT_FALSE(EditorShellTestAccess::App(shell).hasSelection());

  actions = MenuBarActions{};
  actions.selectAll = true;
  EditorShellTestAccess::ApplyMenuActions(shell, actions);
  EXPECT_EQ(EditorShellTestAccess::Source(shell).getSelectedText(),
            EditorShellTestAccess::Source(shell).getText());

  actions = MenuBarActions{};
  actions.deselectAll = true;
  EditorShellTestAccess::ApplyMenuActions(shell, actions);
  EXPECT_TRUE(EditorShellTestAccess::Source(shell).getSelectedText().empty());

  auto label = EditorShellTestAccess::App(shell).document().document().querySelector("#label");
  ASSERT_TRUE(label.has_value());
  EditorShellTestAccess::App(shell).setSelection(*label);
  actions = MenuBarActions{};
  actions.convertTextToOutlines = true;
  EditorShellTestAccess::ApplyMenuActions(shell, actions);
  EXPECT_TRUE(EditorShellTestAccess::FlushQueuedMutationAndRefreshOverlay(shell));
  EXPECT_TRUE(
      EditorShellTestAccess::App(shell).document().document().querySelector("#label_outlines"));

  EditorShellTestAccess::ClearRequestRenderAtEndOfFrame(shell);
  const bool sourceFocusBefore = EditorShellTestAccess::SourceFocusMode(shell);
  const bool compositorDebugBefore = EditorShellTestAccess::ShowCompositorDebugPanel(shell);
  const PerfOverlayMode perfOverlayBefore = EditorShellTestAccess::GetPerfOverlayMode(shell);
  ASSERT_EQ(perfOverlayBefore, PerfOverlayMode::Off);

  actions = MenuBarActions{};
  actions.zoomIn = true;
  actions.zoomOut = true;
  actions.actualSize = true;
  actions.toggleSourceFocusMode = true;
  actions.toggleCompositorDebugPanel = true;
  actions.setPerfOverlayMode = true;
  actions.perfOverlayMode = PerfOverlayMode::FullGraph;
  EditorShellTestAccess::ApplyMenuActions(shell, actions);

  EXPECT_TRUE(EditorShellTestAccess::RequestRenderAtEndOfFrame(shell));
  EXPECT_NE(EditorShellTestAccess::SourceFocusMode(shell), sourceFocusBefore);
  EXPECT_NE(EditorShellTestAccess::ShowCompositorDebugPanel(shell), compositorDebugBefore);
  EXPECT_EQ(EditorShellTestAccess::GetPerfOverlayMode(shell), PerfOverlayMode::FullGraph);
}

TEST(EditorShellTest, SourceFocusedMenuUndoAndRedoKeepDocumentHistoryUntouched) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kInitialSvg, "initial.svg"));
  ASSERT_TRUE(shell.valid());
  TextEditor& source = EditorShellTestAccess::Source(shell);
  const std::string original = source.getText();
  source.setSelection(Coordinates(0, 0), Coordinates(0, 0));
  source.insertText(" ");
  ASSERT_NE(source.getText(), original);
  ASSERT_TRUE(source.canUndo());

  MenuBarActions actions;
  actions.undo = true;
  EditorShellTestAccess::ApplyMenuHistoryActions(shell, actions, /*sourcePaneFocused=*/true);
  EXPECT_EQ(source.getText(), original);
  EXPECT_EQ(EditorShellTestAccess::PendingHistoryActionCount(shell), 0u);

  actions = MenuBarActions{};
  actions.redo = true;
  EditorShellTestAccess::ApplyMenuHistoryActions(shell, actions, /*sourcePaneFocused=*/true);
  EXPECT_NE(source.getText(), original);
  EXPECT_EQ(EditorShellTestAccess::PendingHistoryActionCount(shell), 0u);
}

TEST(EditorShellTest, MenuActionsRouteDialogAndExportRequestsWithoutCurrentPath) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShellOptions options;
  options.initialSource = std::string(kInitialSvg);
  EditorShell shell(window, std::move(options));
  ASSERT_TRUE(shell.valid());

  MenuBarActions actions;
  actions.openAbout = true;
  actions.openFile = true;
  actions.saveFile = true;
  actions.saveFileAs = true;
  actions.exportViewportSvg = true;
  actions.exportViewportSvgWithOverlay = true;
  actions.quit = true;
  actions.undo = true;
  actions.redo = true;

  EditorShellTestAccess::ApplyMenuActions(shell, actions);

  EXPECT_TRUE(EditorShellTestAccess::PendingViewportExport(shell));
  EXPECT_TRUE(EditorShellTestAccess::PendingViewportExportOverlay(shell));
  EXPECT_TRUE(shell.valid());
}

TEST(EditorShellTest, ShapeClipboardCopyCutAndPasteUseCanvasSelection) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kInitialSvg, "initial.svg"));
  ASSERT_TRUE(shell.valid());
  EditorShellTestAccess::UseInMemoryShapeClipboard(shell);

  auto target = EditorShellTestAccess::App(shell).document().document().querySelector("#target");
  ASSERT_TRUE(target.has_value());
  EditorShellTestAccess::App(shell).setSelection(*target);

  EditorShellTestAccess::CopySelectedShapesToClipboard(shell);
  EXPECT_TRUE(EditorShellTestAccess::ShapeClipboardHasText(shell));
  EXPECT_NE(EditorShellTestAccess::ShapeClipboardText(shell).find("target"), std::string::npos);

  EditorShellTestAccess::PasteShapesFromClipboard(shell, /*inFront=*/false);
  EXPECT_TRUE(EditorShellTestAccess::FlushQueuedMutationAndRefreshOverlay(shell));
  EXPECT_NE(EditorShellTestAccess::App(shell).document().document().source().find("target_pasted"),
            std::string_view::npos);

  auto pasted =
      EditorShellTestAccess::App(shell).document().document().querySelector("#target_pasted");
  ASSERT_TRUE(pasted.has_value());
  EditorShellTestAccess::App(shell).setSelection(*pasted);
  EditorShellTestAccess::CutSelectedShapesToClipboard(shell);
  EXPECT_TRUE(EditorShellTestAccess::ShapeClipboardHasText(shell));
  EXPECT_TRUE(EditorShellTestAccess::FlushQueuedMutationAndRefreshOverlay(shell));
  EXPECT_EQ(EditorShellTestAccess::App(shell).document().document().source().find("target_pasted"),
            std::string_view::npos);

  EditorShellTestAccess::ClearShapeClipboard(shell);
  const std::string_view sourceBeforeNullClipboardPaste =
      EditorShellTestAccess::App(shell).document().document().source();
  EditorShellTestAccess::CopySelectedShapesToClipboard(shell);
  EXPECT_FALSE(EditorShellTestAccess::ShapeClipboardHasText(shell));
  EditorShellTestAccess::PasteShapesFromClipboard(shell, /*inFront=*/true);
  (void)EditorShellTestAccess::FlushQueuedMutationAndRefreshOverlay(shell);
  EXPECT_EQ(EditorShellTestAccess::App(shell).document().document().source(),
            sourceBeforeNullClipboardPaste);
}

TEST(EditorShellTest, ShapeClipboardRejectsMalformedAndPastesIntoSelectedGroup) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  constexpr std::string_view kGroupedSvg = R"svg(
<svg xmlns="http://www.w3.org/2000/svg" width="120" height="80" viewBox="0 0 120 80">
  <g id="group"><circle id="inside" cx="12" cy="12" r="4"/></g>
  <rect id="target" x="10" y="12" width="40" height="24" fill="#3366cc"/>
</svg>
)svg";
  EditorShell shell(window, OptionsWithSource(kGroupedSvg, "grouped.svg"));
  ASSERT_TRUE(shell.valid());
  EditorShellTestAccess::UseInMemoryShapeClipboard(shell);

  EditorShellTestAccess::SetShapeClipboardText(shell, "<rect");
  const std::string_view sourceBeforeMalformedPaste =
      EditorShellTestAccess::App(shell).document().document().source();
  EditorShellTestAccess::PasteShapesFromClipboard(shell, /*inFront=*/false);
  (void)EditorShellTestAccess::FlushQueuedMutationAndRefreshOverlay(shell);
  EXPECT_EQ(EditorShellTestAccess::App(shell).document().document().source(),
            sourceBeforeMalformedPaste);

  auto target = EditorShellTestAccess::App(shell).document().document().querySelector("#target");
  auto group = EditorShellTestAccess::App(shell).document().document().querySelector("#group");
  ASSERT_TRUE(target.has_value());
  ASSERT_TRUE(group.has_value());

  EditorShellTestAccess::App(shell).setSelection(*target);
  EditorShellTestAccess::CopySelectedShapesToClipboard(shell);
  ASSERT_TRUE(EditorShellTestAccess::ShapeClipboardHasText(shell));

  EditorShellTestAccess::App(shell).setSelection(*group);
  EditorShellTestAccess::PasteShapesFromClipboard(shell, /*inFront=*/false);
  EXPECT_TRUE(EditorShellTestAccess::FlushQueuedMutationAndRefreshOverlay(shell));
  const std::string_view source = EditorShellTestAccess::App(shell).document().document().source();
  const std::size_t groupOffset = source.find(R"(id="group")");
  const std::size_t pastedOffset = source.find(R"(id="target_pasted")");
  const std::size_t groupCloseOffset = source.find("</g>");
  ASSERT_NE(groupOffset, std::string_view::npos);
  ASSERT_NE(pastedOffset, std::string_view::npos);
  ASSERT_NE(groupCloseOffset, std::string_view::npos);
  EXPECT_GT(pastedOffset, groupOffset);
  EXPECT_LT(pastedOffset, groupCloseOffset);
}

TEST(EditorShellTest, SamplePickerAppearsBeforeGeneratingThumbnailsAcrossFrames) {
  // INVARIANT: Make all cards visible before counting every thumbnail; hidden slots are lazy.
  gui::EditorWindow window(TestWindowOptions({
      .title = "Donner complete sample picker test",
      .initialWidth = 960,
      .initialHeight = 720,
  }));
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_TRUE(shell.valid());

  const std::size_t sampleCount = GetEditorSampleCatalog().size();
  ASSERT_GT(sampleCount, 0u);

  // INVARIANT: Submitting the first picker frame alone must not rasterize previews. Startup
  // must show the carousel before sample raster work can delay it.
  EditorShellTestAccess::CaptureSampleThumbnailPixelsForTesting(shell);
  EditorShellTestAccess::SetShowSamplePicker(shell, true);
  EXPECT_EQ(EditorShellTestAccess::SampleThumbnailCursor(shell), 0u);

  window.beginFrame();
  shell.runFrame();
  window.endFrame();

  ASSERT_EQ(EditorShellTestAccess::VisibleSamplePreviewCount(shell), sampleCount);
  EXPECT_TRUE(EditorShellTestAccess::ShowSamplePicker(shell));
  EXPECT_EQ(EditorShellTestAccess::SampleThumbnailCursor(shell), 0u);
  EXPECT_EQ(EditorShellTestAccess::SampleThumbnailGeneratedCount(shell), 0u);

  EXPECT_EQ(EditorShellTestAccess::RequestedAuxiliaryPreviewCount(shell), 0u);

  // INVARIANT: A real picker frame must schedule the first preview. Once visibility is known,
  // redrawing the whole window while waiting competes with the worker for GPU time.
  ASSERT_TRUE(tests::WaitUntil([&] {
    shell.prepareFrame();
    window.beginFrame();
    shell.runFrame();
    window.endFrame();
    return EditorShellTestAccess::RequestedAuxiliaryPreviewCount(shell) > 0u;
  }));

  std::size_t previousGeneratedCount = EditorShellTestAccess::SampleThumbnailGeneratedCount(shell);
  ASSERT_LE(previousGeneratedCount, 1u);
  const bool allGenerated = tests::WaitUntil([&] {
    EditorShellTestAccess::PumpPickerPreviews(window, shell);
    const auto count = EditorShellTestAccess::SampleThumbnailGeneratedCount(shell);
    EXPECT_LE(count, previousGeneratedCount + 1u)
        << "Only one bounded worker slot may publish a thumbnail at a time";
    previousGeneratedCount = count;
    return count == sampleCount;
  });
  const SampleThumbnailRenderStats thumbnailStats =
      EditorShellTestAccess::SampleThumbnailStats(shell);
  ASSERT_THAT(allGenerated, testing::IsTrue())
      << "Generated " << previousGeneratedCount << " of " << sampleCount
      << " previews; stats=" << testing::PrintToString(thumbnailStats)
      << ", admission=" << window.presentationAdmissionSequence()
      << ", completedAdmission=" << window.completedPresentationAdmissionSequence()
      << ", previewAdmission="
      << testing::PrintToString(EditorShellTestAccess::SampleThumbnailPresentationAdmission(shell))
      << ", registrationsPending="
      << testing::PrintToString(EditorShellTestAccess::SampleThumbnailRegistrationsPending(shell))
      << ", registrationsFailed="
      << testing::PrintToString(EditorShellTestAccess::SampleThumbnailRegistrationsFailed(shell));

  EXPECT_THAT(EditorShellTestAccess::ShowSamplePicker(shell), testing::IsTrue());
  EXPECT_EQ(EditorShellTestAccess::SampleThumbnailSlotCount(shell), sampleCount);
  EXPECT_EQ(EditorShellTestAccess::SampleThumbnailCursor(shell), sampleCount);
  EXPECT_EQ(EditorShellTestAccess::SampleThumbnailGeneratedCount(shell), sampleCount);

  // INVARIANT: Count differences at the identity threshold. Every pair must differ visibly.
  auto signalParams = tests::PixelmatchIdentityParams();
  signalParams.maxMismatchedPixels = std::numeric_limits<int>::max();
  std::vector<svg::RendererBitmap> capturedThumbnails;
  capturedThumbnails.reserve(sampleCount);
  for (std::size_t index = 0; index < sampleCount; ++index) {
    std::optional<svg::RendererBitmap> bitmap =
        EditorShellTestAccess::SampleThumbnailBitmap(shell, index);
    ASSERT_THAT(bitmap, testing::Optional(testing::_))
        << "Missing catalog thumbnail at index " << index;
    ASSERT_THAT(bitmap->empty(), testing::IsFalse())
        << "Empty catalog thumbnail at index " << index;
    capturedThumbnails.push_back(std::move(*bitmap));
    for (std::size_t other = 0; other < index; ++other) {
      int changedPixels = -1;
      tests::CompareBitmapToBitmap(capturedThumbnails.back(), capturedThumbnails[other],
                                   std::format("picker_{}_{}", index, other), signalParams,
                                   &changedPixels);
      EXPECT_GT(changedPixels, 0) << "Samples " << index << " and " << other
                                  << " reused the same preview pixels";
    }
  }

  shell.prepareFrame();
  window.beginFrame();
  shell.runFrame();
  window.endFrame();
  EXPECT_EQ(EditorShellTestAccess::SampleThumbnailCursor(shell), sampleCount);
  EXPECT_EQ(EditorShellTestAccess::SampleThumbnailGeneratedCount(shell), sampleCount);
}

TEST(EditorShellTest, TerminalSampleThumbnailFailuresSettleTheVisibleCard) {
  gui::EditorWindow window = MakeHiddenWindow();
  ASSERT_THAT(window.valid(), testing::IsTrue());

  for (const SampleThumbnailRenderOutcome outcome :
       {SampleThumbnailRenderOutcome::ParseError,
        SampleThumbnailRenderOutcome::RendererUnavailable}) {
    SCOPED_TRACE(testing::PrintToString(outcome));
    EditorShell shell(window, OptionsWithSource(kInitialSvg));
    ASSERT_THAT(shell.valid(), testing::IsTrue());
    EditorShellTestAccess::BeginSampleThumbnailResult(shell, 0u);
    EditorShellTestAccess::HandleSampleThumbnailResult(
        shell, SampleThumbnailRenderResult{
                   .kind = AuxiliaryPreviewKind::Sample, .key = 0u, .outcome = outcome});

    EXPECT_THAT(EditorShellTestAccess::SampleThumbnailRegistrationsFailed(shell),
                testing::ElementsAre(true, false, false, false, false, false));
    EXPECT_THAT(EditorShellTestAccess::SampleThumbnailLaneDrained(shell), testing::IsTrue());
  }
}

#ifdef DONNER_EDITOR_WGPU
TEST(EditorShellTest, SampleThumbnailRecoveryRegistersOneCardPerFrame) {
  gui::EditorWindow window = MakeHiddenWindow();
  ASSERT_THAT(window.valid(), testing::IsTrue());
  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_THAT(shell.valid(), testing::IsTrue());

  std::shared_ptr<const svg::RendererTextureSnapshot> snapshot =
      EditorShellTestAccess::RenderProbeThumbnail(shell);
  ASSERT_THAT(snapshot, testing::NotNull());
  ImGuiRuntimeRenderer* original = CurrentImGuiRuntimeRenderer();
  ASSERT_THAT(original, testing::NotNull());
  struct RestoreUiRenderer {
    ImGuiRuntimeRenderer* original;
    ~RestoreUiRenderer() { original->install(); }
  } restore{original};

  original->uninstall();
  for (const std::size_t index : {0u, 1u}) {
    EditorShellTestAccess::BeginSampleThumbnailResult(shell, index);
    EditorShellTestAccess::HandleSampleThumbnailResult(
        shell, SampleThumbnailRenderResult{.kind = AuxiliaryPreviewKind::Sample,
                                           .key = index,
                                           .outcome = SampleThumbnailRenderOutcome::Rendered,
                                           .textureSnapshot = snapshot});
    const SamplePickerThumbnail refused =
        EditorShellTestAccess::SampleThumbnailForCard(shell, index);
    EXPECT_THAT(refused.texture, testing::Eq(ImTextureID{0}));
  }
  EXPECT_THAT(EditorShellTestAccess::SampleThumbnailRegistrationsFailed(shell),
              testing::ElementsAre(true, true, false, false, false, false));

  original->install();
  window.beginFrame();
  shell.runFrame();
  window.endFrame();

  EXPECT_THAT(EditorShellTestAccess::SampleThumbnailGeneratedCount(shell), testing::Eq(1u))
      << "one picker frame may bind only one newly recovered card";
}

TEST(EditorShellTest, SampleThumbnailRegistrationRecoversAcrossUiRendererGenerations) {
  gui::EditorWindow window = MakeHiddenWindow();
  ASSERT_THAT(window.valid(), testing::IsTrue());
  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_THAT(shell.valid(), testing::IsTrue());

  std::shared_ptr<const svg::RendererTextureSnapshot> snapshot =
      EditorShellTestAccess::RenderProbeThumbnail(shell);
  ASSERT_THAT(snapshot, testing::NotNull());
  ImGuiRuntimeRenderer* original = CurrentImGuiRuntimeRenderer();
  ASSERT_THAT(original, testing::NotNull());
  struct RestoreUiRenderer {
    ImGuiRuntimeRenderer* original;
    ~RestoreUiRenderer() {
      if (ImGuiRuntimeRenderer* current = CurrentImGuiRuntimeRenderer();
          current != nullptr && current != original) {
        current->uninstall();
      }
      original->install();
    }
  } restore{original};

  EditorShellTestAccess::BeginSampleThumbnailResult(shell, 0u);
  EditorShellTestAccess::HandleSampleThumbnailResult(
      shell, SampleThumbnailRenderResult{.kind = AuxiliaryPreviewKind::Sample,
                                         .key = 0u,
                                         .outcome = SampleThumbnailRenderOutcome::Rendered,
                                         .textureSnapshot = snapshot});

  original->uninstall();
  const SamplePickerThumbnail refused = EditorShellTestAccess::SampleThumbnailForCard(shell, 0u);
  EXPECT_THAT(refused.texture, testing::Eq(ImTextureID{0}));
  EXPECT_THAT(EditorShellTestAccess::SampleThumbnailRegistrationsFailed(shell),
              testing::ElementsAre(true, false, false, false, false, false));
  const SamplePickerThumbnail repeated = EditorShellTestAccess::SampleThumbnailForCard(shell, 0u);
  EXPECT_THAT(repeated.texture, testing::Eq(ImTextureID{0}));

  original->install();
  const SamplePickerThumbnail recovered = EditorShellTestAccess::SampleThumbnailForCard(shell, 0u);
  ASSERT_THAT(recovered.texture, testing::Ne(ImTextureID{0}));
  EXPECT_THAT(EditorShellTestAccess::SampleThumbnailRegistrationsFailed(shell),
              testing::Each(false));
  EXPECT_THAT(EditorShellTestAccess::SampleThumbnailGeneratedCount(shell), testing::Eq(1u));
  EXPECT_THAT(
      original->registry().lookup(UiTextureId::FromImTextureId(recovered.texture)).hasResult(),
      testing::IsTrue());

  window.beginFrame();
  ImGui::GetForegroundDrawList()->AddImage(recovered.texture, ImVec2(8.0f, 8.0f),
                                           ImVec2(24.0f, 24.0f));
  window.endFrame();
  const std::size_t retainedBeforeReplacement = original->retainedTextureBackingCountForTest();

  original->uninstall();
  auto replacementRegistry = std::make_unique<UiTextureRegistry>(original->device());
  auto created = ImGuiRuntimeRenderer::Create(original->device(), *replacementRegistry,
                                              gpu::TextureFormat::RGBA8Unorm);
  ASSERT_THAT(created.hasError(), testing::IsFalse());
  std::unique_ptr<ImGuiRuntimeRenderer> replacement = std::move(created).result();
  replacement->install();
  const SamplePickerThumbnail replaced = EditorShellTestAccess::SampleThumbnailForCard(shell, 0u);
  ASSERT_THAT(replaced.texture, testing::Ne(ImTextureID{0}));
  EXPECT_THAT(
      replacementRegistry->lookup(UiTextureId::FromImTextureId(replaced.texture)).hasResult(),
      testing::IsTrue());
  EXPECT_THAT(original->retainedTextureBackingCountForTest(),
              testing::Eq(retainedBeforeReplacement + 1u))
      << "the captured renderer must own the retired backing after replacement";
  const std::size_t registrations = replacementRegistry->liveCount();
  const SamplePickerThumbnail retained = EditorShellTestAccess::SampleThumbnailForCard(shell, 0u);
  EXPECT_THAT(retained.texture, testing::Eq(replaced.texture));
  EXPECT_THAT(replacementRegistry->liveCount(), testing::Eq(registrations));
}
#endif

TEST(EditorShellTest, CancelledSampleThumbnailRemainsEligibleForRetry) {
  gui::EditorWindow window = MakeHiddenWindow();
  ASSERT_THAT(window.valid(), testing::IsTrue());
  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_THAT(shell.valid(), testing::IsTrue());
  EditorShellTestAccess::BeginSampleThumbnailResult(shell, 0u);
  EditorShellTestAccess::HandleSampleThumbnailResult(
      shell, SampleThumbnailRenderResult{.kind = AuxiliaryPreviewKind::Sample,
                                         .key = 0u,
                                         .outcome = SampleThumbnailRenderOutcome::Cancelled});

  EXPECT_THAT(EditorShellTestAccess::SampleThumbnailRegistrationsFailed(shell),
              testing::Each(false));
  EXPECT_THAT(EditorShellTestAccess::SampleThumbnailLaneDrained(shell), testing::IsFalse());
}

TEST(EditorShellTest, InputFramesAdmitNoSamplePreview) {
  gui::EditorWindow window(TestWindowOptions({
      .title = "Sample picker input admission test",
      .initialWidth = 960,
      .initialHeight = 720,
  }));
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_THAT(shell.valid(), testing::IsTrue());
  EditorShellTestAccess::SetShowSamplePicker(shell, true);
  RunShellFrame(window, shell);
  ASSERT_THAT(EditorShellTestAccess::VisibleSamplePreviewCount(shell),
              testing::Eq(GetEditorSampleCatalog().size()));

  // INVARIANT: A frame that consumes input submits no preview, so a press cannot queue background
  // GPU work ahead of the document it opens. The worker's own request counter is the evidence.
  for (int frame = 0; frame < 64; ++frame) {
    ImGui::GetIO().AddMousePosEvent(2.0f + static_cast<float>(frame % 2), 2.0f);
    ASSERT_THAT(window.hasQueuedInputEvents(), testing::IsTrue());
    shell.prepareFrame();
    RunShellFrame(window, shell);
    const SampleThumbnailRenderStats stats = EditorShellTestAccess::SampleThumbnailStats(shell);
    ASSERT_THAT(stats.requested, testing::Eq(0u))
        << "input frame " << frame
        << " submitted a preview; stats=" << testing::PrintToString(stats);
  }

  const SampleThumbnailRenderStats idleStats = EditorShellTestAccess::SampleThumbnailStats(shell);
  ASSERT_THAT(idleStats,
              testing::AllOf(
                  testing::Field("active", &SampleThumbnailRenderStats::active, false),
                  testing::Field("pending", &SampleThumbnailRenderStats::pending, false),
                  testing::Field("resultReady", &SampleThumbnailRenderStats::resultReady, false)));
  ASSERT_THAT(EditorShellTestAccess::SampleThumbnailPresentationAdmission(shell),
              testing::Eq(std::nullopt));
  ASSERT_THAT(shell.nextIdleWakeSeconds(), testing::Optional(testing::_))
      << "the last input frame deferred visible previews with no other preview wake outstanding";

  // Model the demand-driven loop by treating a requested idle timer as due and otherwise
  // requiring a new wake before drawing another frame.
  std::uint64_t consumedWake = window.wakeEventLoopRequestSerialForTesting();
  const bool settledWithoutInput = tests::WaitUntil([&] {
    window.pollIdleGpu();
    const std::uint64_t wake = window.wakeEventLoopRequestSerialForTesting();
    if (wake != consumedWake || shell.nextIdleWakeSeconds().has_value()) {
      consumedWake = wake;
      shell.prepareFrame();
      RunShellFrame(window, shell);
    }
    return EditorShellTestAccess::SampleThumbnailLaneDrained(shell);
  });
  ASSERT_THAT(settledWithoutInput, testing::IsTrue())
      << "preview stats="
      << testing::PrintToString(EditorShellTestAccess::SampleThumbnailStats(shell));
  EXPECT_THAT(EditorShellTestAccess::SampleThumbnailGeneratedCount(shell),
              testing::Eq(GetEditorSampleCatalog().size()));
}

TEST(EditorShellTest, CompletedPreviewHoldsAdmissionUntilItsCardRegisters) {
  gui::EditorWindow window(TestWindowOptions({
      .title = "Sample picker completed preview admission test",
      .initialWidth = 960,
      .initialHeight = 720,
  }));
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_THAT(shell.valid(), testing::IsTrue());
  auto& worker = EditorShellTestAccess::Coordinator(shell).renderWorker();
  EditorShellTestAccess::SetShowSamplePicker(shell, true);
  const bool submitted = tests::WaitUntil([&] {
    shell.prepareFrame();
    RunShellFrame(window, shell);
    return worker.sampleThumbnailRenderStats().requested > 0u;
  });
  ASSERT_THAT(submitted, testing::IsTrue());
  const bool finished =
      tests::WaitUntil([&] { return worker.sampleThumbnailRenderStats().resultReady; });
  ASSERT_THAT(finished, testing::IsTrue());
  ASSERT_THAT(
      worker.sampleThumbnailRenderStats(),
      testing::AllOf(testing::Field("requested", &SampleThumbnailRenderStats::requested, 1u),
                     testing::Field("rendered", &SampleThumbnailRenderStats::rendered, 1u)));

  // The result is consumed after this frame's cards were drawn, so its card is not registered yet.
  EditorShellTestAccess::AdvanceVisiblePreviews(shell);
  EXPECT_THAT(worker.sampleThumbnailRenderStats(),
              testing::Field("requested", &SampleThumbnailRenderStats::requested, 1u))
      << "a finished preview must reach its card before the next preview is submitted";

  // Once frames register the card and its presentation completes, the next preview is admitted.
  const bool admittedNext = tests::WaitUntil([&] {
    shell.prepareFrame();
    RunShellFrame(window, shell);
    return worker.sampleThumbnailRenderStats().requested >= 2u;
  });
  EXPECT_THAT(admittedNext, testing::IsTrue())
      << "stats=" << testing::PrintToString(worker.sampleThumbnailRenderStats());
}

TEST(EditorShellTest, InputFramesLeaveActiveSamplePreviewRunning) {
  gui::EditorWindow window(TestWindowOptions({
      .title = "Sample picker active preview input test",
      .initialWidth = 960,
      .initialHeight = 720,
  }));
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_THAT(shell.valid(), testing::IsTrue());
  auto& worker = EditorShellTestAccess::Coordinator(shell).renderWorker();
  EditorShellTestAccess::SetShowSamplePicker(shell, true);
  // The delay only holds the preview on the worker across the input frame; nothing asserts on it.
  worker.setSampleThumbnailRenderDelayForTesting(std::chrono::seconds(2));
  const bool started = tests::WaitUntil([&] {
    shell.prepareFrame();
    RunShellFrame(window, shell);
    return worker.sampleThumbnailRenderStats().active;
  });
  worker.setSampleThumbnailRenderDelayForTesting(std::chrono::milliseconds(0));
  ASSERT_THAT(started, testing::IsTrue())
      << "stats=" << testing::PrintToString(worker.sampleThumbnailRenderStats());
  const std::uint64_t cancelledBefore = worker.sampleThumbnailRenderStats().cancelled;

  ImGui::GetIO().AddMousePosEvent(2.0f, 2.0f);
  ASSERT_THAT(window.hasQueuedInputEvents(), testing::IsTrue());
  shell.prepareFrame();
  RunShellFrame(window, shell);

  const bool finished =
      tests::WaitUntil([&] { return !worker.sampleThumbnailRenderStats().active; });
  ASSERT_THAT(finished, testing::IsTrue());
  const SampleThumbnailRenderStats stats = worker.sampleThumbnailRenderStats();
  EXPECT_THAT(
      stats,
      testing::AllOf(
          testing::Field("cancelled", &SampleThumbnailRenderStats::cancelled, cancelledBefore),
          testing::Field("resultReady", &SampleThumbnailRenderStats::resultReady, true)))
      << "pointer motion must not cancel a preview that is already on the worker";
}

TEST(EditorShellTest, GeodeSplashSampleClickPublishesFirstDocumentFrame) {
  gui::EditorWindow window(TestWindowOptions({
      .title = "Geode Splash sample load regression",
      .initialWidth = 960,
      .initialHeight = 720,
  }));
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }
  EditorShellOptions options = OptionsWithSource(
      R"(<svg xmlns="http://www.w3.org/2000/svg" width="640" height="400" viewBox="0 0 640 400"/>)");
  options.showWelcome = true;
  EditorShell shell(window, options);
  ASSERT_TRUE(shell.valid());

  shell.prepareFrame();
  window.beginFrame();
  shell.runFrame();
  window.endFrame();
  EditorShellTestAccess::QueueSampleLoad(shell, "geode-splash");
  EditorShellTestAccess::ProcessPendingSampleLoad(shell);
  ASSERT_EQ(EditorShellTestAccess::ActiveSampleId(shell), "geode-splash");
  ASSERT_TRUE(EditorShellTestAccess::SamplePresentationPending(shell));

  bool displayed = false;
  for (const tests::HangGuard guard; guard.active();) {
    shell.prepareFrame();
    window.beginFrame();
    shell.runFrame();
    window.endFrame();
    if (!EditorShellTestAccess::SamplePresentationPending(shell) &&
        EditorShellTestAccess::DisplayedDocVersion(shell) ==
            EditorShellTestAccess::App(shell).document().currentFrameVersion()) {
      displayed = true;
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  EXPECT_TRUE(displayed) << "sample frame did not present: rendererBusy="
                         << EditorShellTestAccess::RendererBusy(shell)
                         << ", version=" << EditorShellTestAccess::DisplayedDocVersion(shell)
                         << ", pending=" << EditorShellTestAccess::SamplePresentationPending(shell);
}

TEST(EditorShellTest, MainDocumentRenderTakesPriorityOverNewCarouselThumbnailWork) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_TRUE(shell.valid());

  // INVARIANT: Drain the initial render before testing thumbnail and foreground priority so
  // unrelated work cannot satisfy the worker-busy assertion.
  for (const tests::HangGuard guard;
       guard.active() && (EditorShellTestAccess::RendererBusy(shell) ||
                          EditorShellTestAccess::RequestRenderAtEndOfFrame(shell));) {
    window.beginFrame();
    shell.runFrame();
    window.endFrame();
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  ASSERT_FALSE(EditorShellTestAccess::RendererBusy(shell));

  EditorShellTestAccess::SetShowSamplePicker(shell, true);
  window.beginFrame();
  shell.runFrame();
  window.endFrame();
  ASSERT_EQ(EditorShellTestAccess::SampleThumbnailGeneratedCount(shell), 0u);

  // INVARIANT: Thumbnail startup must not prevent a foreground request from entering the
  // worker's busy state or rasterize synchronously in the UI pass.
  shell.renderWorkerForReplay().setReplayRenderDelayForTesting(std::chrono::milliseconds(75));
  EditorShellTestAccess::SetRequestRenderAtEndOfFrame(shell);
  window.beginFrame();
  shell.runFrame();
  window.endFrame();

  EXPECT_TRUE(EditorShellTestAccess::RendererBusy(shell));
  EXPECT_EQ(EditorShellTestAccess::SampleThumbnailGeneratedCount(shell), 0u);
  shell.renderWorkerForReplay().setReplayRenderDelayForTesting(std::chrono::milliseconds(0));
}

TEST(EditorShellTest, TeardownKeepsFontProviderUntilTextThumbnailWorkerStopsAndDetachesWake) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  const svg::FontFamilyProvider* previousProvider = svg::FontManager::DefaultFontProvider();
  auto shell = std::make_unique<EditorShell>(window, OptionsWithSource(kInitialSvg));
  ASSERT_TRUE(shell->valid());
  const svg::FontFamilyProvider* shellProvider = &shell->fontCatalog();
  ASSERT_EQ(svg::FontManager::DefaultFontProvider(), shellProvider);

  const EditorSample* textSample = FindEditorSample("text-style");
  ASSERT_NE(textSample, nullptr);
  svg::Renderer thumbnailRoot;

  std::mutex wakeMutex;
  std::condition_variable wakeCv;
  bool wakeEntered = false;
  bool releaseWake = false;
  std::atomic<int> wakeCount{0};
  shell->renderWorkerForReplay().setWakeCallback([&] {
    wakeCount.fetch_add(1, std::memory_order_relaxed);
    std::unique_lock<std::mutex> lock(wakeMutex);
    wakeEntered = true;
    wakeCv.notify_all();
    wakeCv.wait(lock, [&] { return releaseWake; });
  });
  ASSERT_TRUE(shell->renderWorkerForReplay().requestSampleThumbnail(SampleThumbnailRenderRequest{
      .key = 91u,
      .source = std::string(textSample->source),
      .dimensions = Vector2i(192, 120),
      .nativeRenderer = &thumbnailRoot,
  }));

  {
    std::unique_lock<std::mutex> lock(wakeMutex);
    ASSERT_TRUE(wakeCv.wait_for(lock, std::chrono::seconds(5), [&] { return wakeEntered; }))
        << "Expected the text thumbnail worker to reach its completion wake";
  }

  std::atomic<bool> destroyStarted{false};
  std::atomic<bool> destroyFinished{false};
  std::thread destroyer([&] {
    destroyStarted.store(true, std::memory_order_release);
    shell.reset();
    destroyFinished.store(true, std::memory_order_release);
  });
  while (!destroyStarted.load(std::memory_order_acquire)) {
    std::this_thread::yield();
  }

  // INVARIANT: A worker blocked in its copied wake still borrows the FontCatalog. Keep the
  // provider installed until teardown joins that worker.
  const auto providerDeadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(250);
  while (svg::FontManager::DefaultFontProvider() == shellProvider &&
         std::chrono::steady_clock::now() < providerDeadline) {
    std::this_thread::yield();
  }
  EXPECT_EQ(svg::FontManager::DefaultFontProvider(), shellProvider)
      << "EditorShell detached/destroyed its font provider before RenderWorker joined";
  EXPECT_FALSE(destroyFinished.load(std::memory_order_acquire));

  {
    std::lock_guard<std::mutex> lock(wakeMutex);
    releaseWake = true;
  }
  wakeCv.notify_all();
  destroyer.join();

  EXPECT_TRUE(destroyFinished.load(std::memory_order_acquire));
  EXPECT_EQ(svg::FontManager::DefaultFontProvider(), previousProvider);
  const int wakesAfterTeardown = wakeCount.load(std::memory_order_relaxed);
  std::this_thread::sleep_for(std::chrono::milliseconds(25));
  EXPECT_EQ(wakeCount.load(std::memory_order_relaxed), wakesAfterTeardown)
      << "A copied renderer wake callback ran after EditorShell teardown completed";
}

// INVARIANT: Capture at desktop working size with a selection so the Layers footer includes
// both New Layer and Delete controls in layers-panel.png.
TEST(EditorShellTest, LayersPanelFooterRendersInsideTheDockedPanel) {
  gui::EditorWindow window(TestWindowOptions({.title = "Layers panel footer",
                                              .initialWidth = 1280,
                                              .initialHeight = 800,
                                              .forceOffscreenRenderTarget = true,
                                              .enableFramebufferReadback = true},
                                             kTestContentScale));
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }
  constexpr std::string_view kLayeredSvg = R"svg(<svg xmlns="http://www.w3.org/2000/svg"
      viewBox="0 0 200 120" width="200" height="120">
    <g id="background"><rect width="200" height="120" fill="#20304a"/></g>
    <g id="artwork">
      <circle id="sun" cx="150" cy="35" r="18" fill="#f2c14e"/>
      <path id="hill" d="M0 120 C60 60 120 60 200 110 L200 120 Z" fill="#3fb984"/>
    </g>
    <rect id="frame" x="4" y="4" width="192" height="112" fill="none" stroke="#f1f2f4"/>
  </svg>)svg";
  EditorShell shell(window, OptionsWithSource(kLayeredSvg));
  ASSERT_TRUE(shell.valid());
  RunIdleFramesToQuiescence(window, shell, 4);
  EditorApp& app = EditorShellTestAccess::App(shell);
  const std::optional<svg::SVGElement> sun = app.document().document().querySelector("#sun");
  ASSERT_TRUE(sun.has_value());
  app.setSelection(*sun);
  RunIdleFramesToQuiescence(window, shell, 4);

  const ImGuiWindow* layers = ImGui::FindWindowByName(kLayersWindowName);
  ASSERT_NE(layers, nullptr);
  ASSERT_GT(EditorShellTestAccess::VisibleLayerRowCount(shell), 0u);
  const std::optional<LayersPanel::FooterLayout>& footer =
      EditorShellTestAccess::LayersFooterLayout(shell);
  ASSERT_TRUE(footer.has_value());
  EXPECT_TRUE(footer->addLayerEnabled);
  EXPECT_TRUE(footer->deleteEnabled) << "a selected shape can be deleted";
  for (const Box2d& button : {footer->addLayerButton, footer->deleteButton}) {
    EXPECT_GE(button.topLeft.x, layers->Pos.x);
    EXPECT_GE(button.topLeft.y, layers->Pos.y);
    EXPECT_LE(button.bottomRight.x, layers->Pos.x + layers->Size.x);
    EXPECT_LE(button.bottomRight.y, layers->Pos.y + layers->Size.y)
        << "the footer is pinned inside the panel";
  }

  if (const char* directory = std::getenv("TEST_UNDECLARED_OUTPUTS_DIR")) {
    const svg::RendererBitmap frame = CaptureShellFrame(window, shell);
    ASSERT_FALSE(frame.empty());
    const double scale = frame.dimensions.x / static_cast<double>(ImGui::GetIO().DisplaySize.x);
    const int x0 = std::clamp(static_cast<int>(layers->Pos.x * scale), 0, frame.dimensions.x);
    const int y0 = std::clamp(static_cast<int>(layers->Pos.y * scale), 0, frame.dimensions.y);
    const int x1 = std::clamp(static_cast<int>((layers->Pos.x + layers->Size.x) * scale), x0,
                              frame.dimensions.x);
    const int y1 = std::clamp(static_cast<int>((layers->Pos.y + layers->Size.y) * scale), y0,
                              frame.dimensions.y);
    std::vector<uint8_t> panelPixels;
    panelPixels.reserve(static_cast<std::size_t>(x1 - x0) * static_cast<std::size_t>(y1 - y0) * 4u);
    for (int y = y0; y < y1; ++y) {
      const uint8_t* row = frame.pixels.data() + static_cast<std::size_t>(y) * frame.rowBytes;
      panelPixels.insert(panelPixels.end(), row + static_cast<std::size_t>(x0) * 4u,
                         row + static_cast<std::size_t>(x1) * 4u);
    }
    const auto file = std::filesystem::path(directory) / "layers-panel.png";
    EXPECT_TRUE(svg::RendererImageIO::writeRgbaPixelsToPngFile(file.c_str(), panelPixels, x1 - x0,
                                                               y1 - y0));
  }
}

/// Window options large enough for the docked Layers panel to draw.
gui::EditorWindowOptions LayersPanelWindowOptions(const char* title) {
  return TestWindowOptions({.title = title,
                            .initialWidth = 1280,
                            .initialHeight = 800,
                            .forceOffscreenRenderTarget = true,
                            .enableFramebufferReadback = true},
                           kTestContentScale);
}

/// Press and release @p key over two shell frames with the docked Layers window focused, as a
/// click on the panel's blank area leaves it. Returns whether the panel reported keyboard focus
/// on the press frame.
bool PressKeyWithLayersPanelFocused(gui::EditorWindow& window, EditorShell& shell, ImGuiKey key) {
  const auto focusLayers = [] {
    if (ImGuiWindow* layers = ImGui::FindWindowByName(kLayersWindowName)) {
      ImGui::FocusWindow(layers);
    }
  };
  focusLayers();
  ImGui::GetIO().AddKeyEvent(key, true);
  RunShellFrame(window, shell);
  const bool panelFocused = EditorShellTestAccess::Layers(shell).hasKeyboardFocus();
  focusLayers();
  ImGui::GetIO().AddKeyEvent(key, false);
  RunShellFrame(window, shell);
  return panelFocused;
}

/// Start an in-canvas text session on `#label` the way a double click with the Select tool does.
void BeginTextSessionOnLabel(EditorShell& shell) {
  EditorApp& app = EditorShellTestAccess::App(shell);
  const std::optional<svg::SVGElement> label = app.document().document().querySelector("#label");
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
}

/// Place a pen anchor at @p documentPoint with a click.
void ClickPenAnchor(EditorShell& shell, const Vector2d& documentPoint) {
  shell.queueDocumentSpaceReplayInputForTesting(EditorShellDocumentReplayInput{
      .documentPoint = documentPoint,
      .leftMouseDown = true,
      .leftMousePressed = true,
  });
  EditorShellTestAccess::ApplyPendingDocumentSpaceReplayInput(shell);
  shell.queueDocumentSpaceReplayInputForTesting(EditorShellDocumentReplayInput{
      .documentPoint = documentPoint,
      .leftMouseReleased = true,
  });
  EditorShellTestAccess::ApplyPendingDocumentSpaceReplayInput(shell);
}

enum class PenFocusDraftKind { Fresh, Reopened };

std::string PenFocusChangeSvg(PenFocusDraftKind kind, bool pathInDefinition) {
  const std::string path =
      kind == PenFocusDraftKind::Reopened
          ? (pathInDefinition
                 ? R"svg(<path id="subject" d="M 10 10 L 20 10" fill="none" stroke="black"/>)svg"
                 : R"svg(<path id="subject" d="M 10 70 L 20 70" fill="none" stroke="black"/>)svg")
          : "";
  return R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="200" height="120">)svg"
         R"svg(<defs><g id="tile"><rect width="5" height="5" fill="blue"/>)svg" +
         (pathInDefinition ? path : "") +
         R"svg(</g></defs>)svg"
         R"svg(<use id="instance" href="#tile" transform="translate(60 30)"/>)svg" +
         (pathInDefinition ? "" : path) + "</svg>";
}

class EditorShellPenFocusChangeTest : public ::testing::TestWithParam<PenFocusDraftKind> {};

TEST_P(EditorShellPenFocusChangeTest, BreadcrumbFinishesDraftBeforeLeavingFocusedInstance) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(PenFocusChangeSvg(GetParam(), true)));
  ASSERT_TRUE(shell.valid());
  EditorApp& app = EditorShellTestAccess::App(shell);
  const std::optional<svg::SVGElement> instance =
      app.document().document().querySelector("#instance");
  ASSERT_THAT(instance, testing::Optional(testing::_));
  ASSERT_TRUE(app.enterUseEdit(*instance));
  DriveGlobalShortcut(shell, {ImGuiKey_P});
  ASSERT_TRUE(EditorShellTestAccess::ActiveToolIsPen(shell));
  const std::string before(app.document().document().source());

  if (GetParam() == PenFocusDraftKind::Fresh) {
    ClickPenAnchor(shell, Vector2d(70.0, 40.0));
    ClickPenAnchor(shell, Vector2d(90.0, 40.0));
  } else {
    const std::optional<svg::SVGElement> subject =
        app.document().document().querySelector("#subject");
    ASSERT_THAT(subject, testing::Optional(testing::_));
    app.setSelection(*subject);
    ClickPenAnchor(shell, Vector2d(80.0, 40.0));
    ClickPenAnchor(shell, Vector2d(80.0, 60.0));
  }
  ASSERT_TRUE(EditorShellTestAccess::PenToolIsDrafting(shell));

  ASSERT_TRUE(EditorShellTestAccess::ExitEditingScope(shell));
  EXPECT_FALSE(EditorShellTestAccess::PenToolIsDrafting(shell));
  EXPECT_THAT(app.focusedUse(), testing::Eq(std::nullopt));
  EXPECT_THAT(app.editingScope(), testing::Eq(std::nullopt));
  ASSERT_THAT(app.undoTimeline().entryCount(), testing::Eq(1u));
  const std::optional<svg::SVGElement> committed = app.document().document().querySelector(
      GetParam() == PenFocusDraftKind::Fresh ? "#tile > path" : "#subject");
  ASSERT_THAT(committed, testing::Optional(testing::_));
  EXPECT_THAT(std::string(committed->cast<svg::SVGPathElement>().d()),
              testing::Eq(GetParam() == PenFocusDraftKind::Fresh ? "M 10 10 L 30 10"
                                                                 : "M 10 10 L 20 10 L 20 30"));
  const std::string afterFocusChange(app.document().document().source());

  ClickPenAnchor(shell, Vector2d(5.0, 5.0));
  ClickPenAnchor(shell, Vector2d(25.0, 5.0));
  DriveGlobalShortcut(shell, {ImGuiKey_Enter});
  ASSERT_FALSE(EditorShellTestAccess::PenToolIsDrafting(shell));
  ASSERT_THAT(app.selectedElements(), testing::SizeIs(1u));
  EXPECT_THAT(app.selectedElements().front().parentElement(),
              testing::Optional(app.document().document().svgElement()));
  EXPECT_THAT(std::string(app.selectedElements().front().cast<svg::SVGPathElement>().d()),
              testing::Eq("M 5 5 L 25 5"));
  ASSERT_THAT(app.undoTimeline().entryCount(), testing::Eq(2u));

  app.undo();
  (void)app.flushFrame();
  EXPECT_THAT(std::string(app.document().document().source()), testing::Eq(afterFocusChange));
  app.undo();
  (void)app.flushFrame();
  EXPECT_THAT(std::string(app.document().document().source()), testing::Eq(before));
}

TEST_P(EditorShellPenFocusChangeTest, PaintDefinitionFinishesDraftBeforeEnteringFocusedInstance) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(PenFocusChangeSvg(GetParam(), false)));
  ASSERT_TRUE(shell.valid());
  EditorApp& app = EditorShellTestAccess::App(shell);
  DriveGlobalShortcut(shell, {ImGuiKey_P});
  ASSERT_TRUE(EditorShellTestAccess::ActiveToolIsPen(shell));
  const std::string before(app.document().document().source());

  if (GetParam() == PenFocusDraftKind::Fresh) {
    ClickPenAnchor(shell, Vector2d(10.0, 70.0));
    ClickPenAnchor(shell, Vector2d(30.0, 70.0));
  } else {
    const std::optional<svg::SVGElement> subject =
        app.document().document().querySelector("#subject");
    ASSERT_THAT(subject, testing::Optional(testing::_));
    app.setSelection(*subject);
    ClickPenAnchor(shell, Vector2d(20.0, 70.0));
    ClickPenAnchor(shell, Vector2d(40.0, 70.0));
  }
  ASSERT_TRUE(EditorShellTestAccess::PenToolIsDrafting(shell));
  const std::optional<svg::SVGElement> instance =
      app.document().document().querySelector("#instance");
  ASSERT_THAT(instance, testing::Optional(testing::_));
  app.setSelection(*instance);
  EditorShellTestAccess::RefreshPaintPopup(shell, PaintProperty::Fill);
  ASSERT_THAT(EditorShellTestAccess::PaintPopup(shell).readOnlyAction(),
              testing::Eq(PaintReadOnlyAction::EditDefinition));

  ASSERT_TRUE(EditorShellTestAccess::EditPaintDefinition(shell));
  EXPECT_FALSE(EditorShellTestAccess::PenToolIsDrafting(shell));
  ASSERT_THAT(app.focusedUse(), testing::Optional(*instance));
  ASSERT_THAT(app.editingScope(), testing::Optional(testing::_));
  EXPECT_THAT(app.editingScope()->id(), testing::Eq("tile"));
  ASSERT_THAT(app.undoTimeline().entryCount(), testing::Eq(1u));
  const std::optional<svg::SVGElement> committed = app.document().document().querySelector(
      GetParam() == PenFocusDraftKind::Fresh ? "path" : "#subject");
  ASSERT_THAT(committed, testing::Optional(testing::_));
  EXPECT_THAT(std::string(committed->cast<svg::SVGPathElement>().d()),
              testing::Eq(GetParam() == PenFocusDraftKind::Fresh ? "M 10 70 L 30 70"
                                                                 : "M 10 70 L 20 70 L 40 70"));
  const std::string afterFocusChange(app.document().document().source());

  ClickPenAnchor(shell, Vector2d(70.0, 40.0));
  ClickPenAnchor(shell, Vector2d(90.0, 40.0));
  DriveGlobalShortcut(shell, {ImGuiKey_Enter});
  ASSERT_FALSE(EditorShellTestAccess::PenToolIsDrafting(shell));
  ASSERT_THAT(app.selectedElements(), testing::SizeIs(1u));
  const std::optional<svg::SVGElement> parent = app.selectedElements().front().parentElement();
  ASSERT_THAT(parent, testing::Optional(testing::_));
  EXPECT_THAT(parent->id(), testing::Eq("tile"));
  EXPECT_THAT(std::string(app.selectedElements().front().cast<svg::SVGPathElement>().d()),
              testing::Eq("M 10 10 L 30 10"));
  ASSERT_THAT(app.undoTimeline().entryCount(), testing::Eq(2u));

  app.undo();
  (void)app.flushFrame();
  EXPECT_THAT(std::string(app.document().document().source()), testing::Eq(afterFocusChange));
  app.undo();
  (void)app.flushFrame();
  EXPECT_THAT(std::string(app.document().document().source()), testing::Eq(before));
}

INSTANTIATE_TEST_SUITE_P(DraftKinds, EditorShellPenFocusChangeTest,
                         testing::Values(PenFocusDraftKind::Fresh, PenFocusDraftKind::Reopened),
                         [](const testing::TestParamInfo<PenFocusDraftKind>& info) {
                           return info.param == PenFocusDraftKind::Fresh ? "Fresh" : "Reopened";
                         });

TEST(EditorShellTest, BackspaceInATextSessionWithTheLayersPanelFocusedOnlyEditsTheText) {
  gui::EditorWindow window(LayersPanelWindowOptions("Layers key owner: text session"));
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kInitialSvg, "layers-text-session-key.svg"));
  ASSERT_TRUE(shell.valid());
  RunIdleFramesToQuiescence(window, shell, 4);
  EditorApp& app = EditorShellTestAccess::App(shell);
  BeginTextSessionOnLabel(shell);
  RunIdleFramesToQuiescence(window, shell, 2);
  ASSERT_TRUE(EditorShellTestAccess::TextToolIsEditing(shell));
  const std::string before(app.document().document().source());

  EXPECT_TRUE(PressKeyWithLayersPanelFocused(window, shell, ImGuiKey_Backspace))
      << "the scenario needs the Layers panel to hold keyboard focus";
  RunIdleFramesToQuiescence(window, shell, 2);

  EXPECT_TRUE(app.document().document().querySelector("#label").has_value())
      << "Backspace belongs to the text session; the panel must not delete the element under edit";
  EXPECT_TRUE(EditorShellTestAccess::TextToolIsEditing(shell));
  EXPECT_NE(std::string(app.document().document().source()), before)
      << "the text session handles the key";
}

TEST(EditorShellTest, BackspaceInAPenDraftWithTheLayersPanelFocusedOnlyRemovesTheLastAnchor) {
  gui::EditorWindow window(LayersPanelWindowOptions("Layers key owner: pen draft"));
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kInitialSvg, "layers-pen-draft-key.svg"));
  ASSERT_TRUE(shell.valid());
  RunIdleFramesToQuiescence(window, shell, 4);
  EditorApp& app = EditorShellTestAccess::App(shell);
  DriveGlobalShortcut(shell, {ImGuiKey_P});
  ASSERT_TRUE(EditorShellTestAccess::ActiveToolIsPen(shell));
  ClickPenAnchor(shell, Vector2d(12.0, 18.0));
  ClickPenAnchor(shell, Vector2d(60.0, 40.0));
  RunIdleFramesToQuiescence(window, shell, 2);
  ASSERT_TRUE(EditorShellTestAccess::PenToolIsDrafting(shell));
  ASSERT_EQ(app.selectedElements().size(), 1u);
  const svg::SVGElement draft = app.selectedElements().front();

  EXPECT_TRUE(PressKeyWithLayersPanelFocused(window, shell, ImGuiKey_Backspace))
      << "the scenario needs the Layers panel to hold keyboard focus";
  RunIdleFramesToQuiescence(window, shell, 2);

  EXPECT_TRUE(EditorShellTestAccess::PenToolIsDrafting(shell))
      << "Backspace removes the last anchor and the draft continues";
  EXPECT_TRUE(draft.parentElement().has_value()) << "the panel must not also delete the draft path";
}

TEST(EditorShellTest, DeleteWithTheLayersPanelFocusedSkipsTheCanvasDeleteShortcut) {
  constexpr std::string_view kLockedMixSvg = R"svg(<svg xmlns="http://www.w3.org/2000/svg"
      viewBox="0 0 120 80" width="120" height="80">
    <rect id="locked" x="4" y="4" width="40" height="30" data-donner-locked="true"/>
    <rect id="unlocked" x="60" y="4" width="40" height="30"/>
  </svg>)svg";
  gui::EditorWindow window(LayersPanelWindowOptions("Layers key owner: canvas shortcut"));
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kLockedMixSvg, "layers-canvas-shortcut.svg"));
  ASSERT_TRUE(shell.valid());
  RunIdleFramesToQuiescence(window, shell, 4);
  EditorApp& app = EditorShellTestAccess::App(shell);
  const std::optional<svg::SVGElement> locked = app.document().document().querySelector("#locked");
  const std::optional<svg::SVGElement> unlocked =
      app.document().document().querySelector("#unlocked");
  ASSERT_TRUE(locked.has_value());
  ASSERT_TRUE(unlocked.has_value());
  app.setSelection(std::vector<svg::SVGElement>{*locked, *unlocked});
  RunIdleFramesToQuiescence(window, shell, 2);

  EXPECT_TRUE(PressKeyWithLayersPanelFocused(window, shell, ImGuiKey_Delete))
      << "the scenario needs the Layers panel to hold keyboard focus";
  RunIdleFramesToQuiescence(window, shell, 2);

  // INVARIANT: Only the panel refuses the entire delete for a mixed locked selection. If the
  // canvas handles the key too, the unlocked elements disappear.
  EXPECT_TRUE(app.document().document().querySelector("#locked").has_value());
  EXPECT_TRUE(app.document().document().querySelector("#unlocked").has_value())
      << "the canvas Delete shortcut must stand down while the Layers panel has focus";
}

// INVARIANT: Drive the shared footer and row-delete entry point with session hooks installed.
// A live session defers deletion until after the Layers draw.
TEST(EditorShellTest, LayersDeleteDuringATextSessionCommitsTheSessionBeforeDeleting) {
  gui::EditorWindow window(LayersPanelWindowOptions("Layers delete: text session"));
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kInitialSvg, "layers-delete-text-session.svg"));
  ASSERT_TRUE(shell.valid());
  RunIdleFramesToQuiescence(window, shell, 4);
  EditorApp& app = EditorShellTestAccess::App(shell);
  BeginTextSessionOnLabel(shell);
  ASSERT_EQ(app.selectedElements().size(), 1u);
  ASSERT_EQ(app.selectedElements().front().id(), "label");

  EXPECT_EQ(EditorShellTestAccess::Layers(shell).requestDeleteSelection(app),
            LayersPanel::DeleteRequestResult::DeferredUntilToolSessionEnds);
  EXPECT_TRUE(EditorShellTestAccess::TextToolIsEditing(shell)) << "nothing ends mid-render";
  RunShellFrame(window, shell);
  EXPECT_FALSE(EditorShellTestAccess::TextToolIsEditing(shell))
      << "the session ends through its commit path before the delete";
  RunIdleFramesToQuiescence(window, shell, 2);
  EXPECT_FALSE(app.document().document().querySelector("#label").has_value());
}

TEST(EditorShellTest, LayersDeleteRefusedForALockedSelectionLeavesTheTextSessionOpen) {
  gui::EditorWindow window(LayersPanelWindowOptions("Layers delete: refused in a session"));
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kInitialSvg, "layers-delete-refused-session.svg"));
  ASSERT_TRUE(shell.valid());
  RunIdleFramesToQuiescence(window, shell, 4);
  EditorApp& app = EditorShellTestAccess::App(shell);
  BeginTextSessionOnLabel(shell);
  ASSERT_TRUE(EditorShellTestAccess::TextToolIsEditing(shell));
  const std::optional<svg::SVGElement> target = app.document().document().querySelector("#target");
  ASSERT_TRUE(target.has_value());
  app.setElementLocked(*target, true);
  ASSERT_TRUE(app.flushFrame());
  app.setSelection(*target);

  EXPECT_EQ(EditorShellTestAccess::Layers(shell).requestDeleteSelection(app),
            LayersPanel::DeleteRequestResult::RefusedLocked);
  RunShellFrame(window, shell);
  EXPECT_TRUE(EditorShellTestAccess::TextToolIsEditing(shell))
      << "a refused delete does not commit the session";
  EXPECT_TRUE(app.document().document().querySelector("#target").has_value());
}

TEST(EditorShellTest, LayersDeleteDuringASingleAnchorPenDraftOnlyDiscardsTheDraft) {
  gui::EditorWindow window(LayersPanelWindowOptions("Layers delete: pen draft"));
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kInitialSvg, "layers-delete-pen-draft.svg"));
  ASSERT_TRUE(shell.valid());
  RunIdleFramesToQuiescence(window, shell, 4);
  EditorApp& app = EditorShellTestAccess::App(shell);
  DriveGlobalShortcut(shell, {ImGuiKey_P});
  ClickPenAnchor(shell, Vector2d(12.0, 18.0));
  ASSERT_TRUE(EditorShellTestAccess::PenToolIsDrafting(shell));

  EXPECT_EQ(EditorShellTestAccess::Layers(shell).requestDeleteSelection(app),
            LayersPanel::DeleteRequestResult::DeferredUntilToolSessionEnds);
  EXPECT_EQ(EditorShellTestAccess::Layers(shell).finishDeferredDelete(app),
            LayersPanel::DeleteRequestResult::NothingToDelete);
  EXPECT_FALSE(EditorShellTestAccess::PenToolIsDrafting(shell));
  RunIdleFramesToQuiescence(window, shell, 2);
  svg::SVGDocument& document = app.document().document();
  EXPECT_FALSE(document.querySelector("path").has_value()) << "the draft path is discarded";
  for (const char* selector : {"#background", "#target", "#label"}) {
    EXPECT_TRUE(document.querySelector(selector).has_value()) << selector << " is kept";
  }
}

TEST(EditorShellTest, PendingEndOfFrameRenderDoesNotStarveSidebarSnapshotRefresh) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_TRUE(shell.valid());
  ASSERT_FALSE(EditorShellTestAccess::RendererBusy(shell));
  ASSERT_EQ(EditorShellTestAccess::VisibleLayerRowCount(shell), 0u);

  EditorShellTestAccess::SetRequestRenderAtEndOfFrame(shell);
  window.beginFrame();
  EditorShellTestAccess::RenderSidebars(shell);
  window.endFrame();

  EXPECT_GT(EditorShellTestAccess::VisibleLayerRowCount(shell), 0u);
}

TEST(EditorShellTest, SamplePickerRendersDiscardConfirmationForDirtyDocument) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_TRUE(shell.valid());

  // INVARIANT: Make the document dirty to exercise discard confirmation rather than direct replace.
  EditorShellTestAccess::Source(shell).setText("<svg>unsaved edits</svg>");
  EditorShellTestAccess::QueueSampleLoad(shell, "basic-shapes");
  EXPECT_TRUE(EditorShellTestAccess::ShowSamplePicker(shell));

  for (int frame = 0; frame < 3; ++frame) {
    window.beginFrame();
    shell.runFrame();
    window.endFrame();
  }

  EXPECT_TRUE(EditorShellTestAccess::PendingSampleLoadNeedsConfirmation(shell));
  EXPECT_EQ(EditorShellTestAccess::PendingSampleLoad(shell), "basic-shapes");
  EXPECT_TRUE(EditorShellTestAccess::ShowSamplePicker(shell));
}

namespace {

/// Run one editor frame with an injected mouse state (compact-UI click driver).
void RunFrameWithMouse(gui::EditorWindow& window, EditorShell& shell, const ImVec2& mouse,
                       bool mouseDown) {
  ImGuiIO& io = ImGui::GetIO();
  io.AddMousePosEvent(mouse.x, mouse.y);
  io.AddMouseButtonEvent(0, mouseDown);
  window.beginFrame();
  shell.runFrame();
  window.endFrame();
}

const DocumentPixelCapture* WaitForDocumentPixelCapture(gui::EditorWindow& window,
                                                        EditorShell& shell) {
  for (const tests::HangGuard guard; guard.active();) {
    RunFrameWithMouse(window, shell, ImVec2(-1.0f, -1.0f), false);
    if (!shell.renderWorkerForReplay().waitUntilNoRenderInFlightForTesting(guard.deadline())) {
      return nullptr;
    }
    RunFrameWithMouse(window, shell, ImVec2(-1.0f, -1.0f), false);
    if (const DocumentPixelCapture* capture = EditorShellTestAccess::PixelCapture(shell)) {
      return capture;
    }
    // INVARIANT: Let the wall-clock debounce mature before input. A fixed count of fast frames
    // does not ensure the canvas commit is due.
    std::this_thread::sleep_for(std::chrono::milliseconds(15));
  }
  return nullptr;
}

svg::RendererBitmap CaptureFrameWithMouse(gui::EditorWindow& window, EditorShell& shell,
                                          const ImVec2& mouse) {
  // INVARIANT: Wait before queuing input so event polling cannot interleave with the test click.
  ExpectPresentationSlot(window);
  ImGuiIO& io = ImGui::GetIO();
  io.AddMousePosEvent(mouse.x, mouse.y);
  io.AddMouseButtonEvent(0, false);
  window.beginFrame();
  shell.runFrame();
  return window.endFrameAndReadPixels();
}

void WriteEditorScreenshot(const svg::RendererBitmap& bitmap, std::string_view name) {
  const char* outputDir = std::getenv("TEST_UNDECLARED_OUTPUTS_DIR");
  ASSERT_NE(outputDir, nullptr);
  ASSERT_FALSE(bitmap.empty());
  const std::filesystem::path path = std::filesystem::path(outputDir) / name;
  EXPECT_TRUE(svg::RendererImageIO::writeRgbaPixelsToPngFile(
      path.string().c_str(), bitmap.pixels, bitmap.dimensions.x, bitmap.dimensions.y,
      bitmap.rowBytes / 4u));
}

svg::RendererBitmap CapturePaintWidgetFrame(gui::EditorWindow& window, EditorShell& shell,
                                            const ImVec2& cursor) {
  ExpectPresentationSlot(window);
  ImGuiIO& io = ImGui::GetIO();
  io.AddMousePosEvent(-1.0f, -1.0f);
  io.AddMouseButtonEvent(0, false);
  window.beginFrame();
  constexpr ImGuiWindowFlags kHostFlags =
      ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoSavedSettings;
  ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f), ImGuiCond_Always);
  ImGui::SetNextWindowSize(ImVec2(220.0f, 100.0f), ImGuiCond_Always);
  ImGui::Begin("EditorShellPaintWidgetCaptureHost", nullptr, kHostFlags);
  ImGui::SetCursorScreenPos(cursor);
  EditorShellTestAccess::RenderFillStrokeToolbarWidget(shell);
  ImGui::End();
  return window.endFrameAndReadPixels();
}

/// Hover, press, and release at @p pos; ImGui buttons fire on release.
void ClickAt(gui::EditorWindow& window, EditorShell& shell, const ImVec2& pos) {
  RunFrameWithMouse(window, shell, pos, /*mouseDown=*/false);
  RunFrameWithMouse(window, shell, pos, /*mouseDown=*/true);
  RunFrameWithMouse(window, shell, pos, /*mouseDown=*/false);
}

enum class HistoryAvailability {
  None,
  UndoOnly,
  RedoOnly,
  UndoAndRedo,
};

HistoryAvailability CurrentHistoryAvailability(const EditorApp& app) {
  if (app.canUndo()) {
    return app.canRedo() ? HistoryAvailability::UndoAndRedo : HistoryAvailability::UndoOnly;
  }
  return app.canRedo() ? HistoryAvailability::RedoOnly : HistoryAvailability::None;
}

bool RunFramesUntilHistoryState(gui::EditorWindow& window, EditorShell& shell,
                                HistoryAvailability expectedAvailability) {
  for (const tests::HangGuard guard; guard.active();) {
    if (CurrentHistoryAvailability(EditorShellTestAccess::App(shell)) == expectedAvailability) {
      return true;
    }
    RunFrameWithMouse(window, shell, ImVec2(-1.0f, -1.0f), /*mouseDown=*/false);
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  return false;
}

/// Center of the Nth compact top-bar button (Open, Undo, Redo, Layers,
/// Inspector), derived from the same layout math as renderCompactTopBar.
ImVec2 CompactTopBarButtonCenter(const gui::EditorWindow& window, const EditorShell& shell,
                                 int buttonIndex) {
  const EditorAdaptiveUiLayout& layout = EditorShellTestAccess::AdaptiveUiLayout(shell);
  const float targetSize = std::max(44.0f, layout.toolButtonSize);
  constexpr float kButtonGap = 4.0f;
  const int buttonCount = EditorShellTestAccess::CanUseRecordingControls(shell) ? 6 : 5;
  const float controlsWidth = targetSize * buttonCount + kButtonGap * (buttonCount - 1);
  const float controlsX =
      std::max(8.0f, static_cast<float>(window.windowSize().x) - controlsWidth - 8.0f);
  const float x = controlsX + static_cast<float>(buttonIndex) * (targetSize + kButtonGap);
  return ImVec2(x + targetSize * 0.5f, 4.0f + targetSize * 0.5f);
}

}  // namespace

TEST(EditorShellTest, CompactTopBarButtonsToggleSheetsAndSamplePicker) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_TRUE(shell.valid());

  // INVARIANT: Keep the test window under the compact height threshold so it uses the five-button
  // bar.
  RunFrameWithMouse(window, shell, ImVec2(-1.0f, -1.0f), /*mouseDown=*/false);
  ASSERT_TRUE(EditorShellTestAccess::AdaptiveUiLayout(shell).compactTouch());
  EXPECT_FALSE(EditorShellTestAccess::CompactPanelVisible(shell));

  ClickAt(window, shell, CompactTopBarButtonCenter(window, shell, 3));
  EXPECT_TRUE(EditorShellTestAccess::CompactPanelVisible(shell));
  EXPECT_FALSE(EditorShellTestAccess::CompactInspectorSheet(shell));

  ClickAt(window, shell, CompactTopBarButtonCenter(window, shell, 4));
  EXPECT_TRUE(EditorShellTestAccess::CompactPanelVisible(shell));
  EXPECT_TRUE(EditorShellTestAccess::CompactInspectorSheet(shell));

  ClickAt(window, shell, CompactTopBarButtonCenter(window, shell, 4));
  EXPECT_FALSE(EditorShellTestAccess::CompactPanelVisible(shell));

  EXPECT_FALSE(EditorShellTestAccess::ShowSamplePicker(shell));
  ClickAt(window, shell, CompactTopBarButtonCenter(window, shell, 0));
  EXPECT_TRUE(EditorShellTestAccess::ShowSamplePicker(shell));
  EXPECT_TRUE(EditorShellTestAccess::PendingSampleLoad(shell).empty());
}

TEST(EditorShellTest, CompactUndoRedoButtonsDriveDocumentHistory) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kInitialSvg, "initial.svg"));
  ASSERT_TRUE(shell.valid());
  EditorShellTestAccess::UseInMemoryShapeClipboard(shell);

  auto target = EditorShellTestAccess::App(shell).document().document().querySelector("#target");
  ASSERT_TRUE(target.has_value());
  EditorShellTestAccess::App(shell).setSelection(*target);
  EditorShellTestAccess::CopySelectedShapesToClipboard(shell);
  EditorShellTestAccess::PasteShapesFromClipboard(shell, /*inFront=*/false);
  ASSERT_TRUE(EditorShellTestAccess::FlushQueuedMutationAndRefreshOverlay(shell));
  ASSERT_TRUE(EditorShellTestAccess::App(shell).canUndo());

  shell.renderWorkerForReplay().setReplayRenderDelayForTesting(std::chrono::milliseconds(200));
  RunFrameWithMouse(window, shell, ImVec2(-1.0f, -1.0f), /*mouseDown=*/false);
  ASSERT_TRUE(EditorShellTestAccess::AdaptiveUiLayout(shell).compactTouch());
  ASSERT_TRUE(shell.renderWorkerForReplay().isBusy());

  ClickAt(window, shell, CompactTopBarButtonCenter(window, shell, 1));
  ASSERT_TRUE(RunFramesUntilHistoryState(window, shell, HistoryAvailability::RedoOnly));
  EXPECT_FALSE(EditorShellTestAccess::App(shell).canUndo());
  EXPECT_TRUE(EditorShellTestAccess::App(shell).canRedo());

  ClickAt(window, shell, CompactTopBarButtonCenter(window, shell, 2));
  ASSERT_TRUE(RunFramesUntilHistoryState(window, shell, HistoryAvailability::UndoOnly));
  EXPECT_TRUE(EditorShellTestAccess::App(shell).canUndo());
  EXPECT_FALSE(EditorShellTestAccess::App(shell).canRedo());
}

/// A drawing whose only shape cannot be pasted again, because its fill names a missing element.
constexpr std::string_view kUnpastableSvg = R"svg(
<svg xmlns="http://www.w3.org/2000/svg" width="120" height="80" viewBox="0 0 120 80">
  <rect id="target" fill="url(#gone) red" width="40" height="24"/>
</svg>
)svg";

/// Cut the shape of \ref kUnpastableSvg and paste it, which is refused.
void CutAndPasteUnpastableShape(gui::EditorWindow& window, EditorShell& shell) {
  EditorShellTestAccess::UseInMemoryShapeClipboard(shell);
  RunFrameWithMouse(window, shell, ImVec2(-1.0f, -1.0f), /*mouseDown=*/false);
  EditorApp& app = EditorShellTestAccess::App(shell);
  const auto target = app.document().document().querySelector("#target");
  ASSERT_THAT(target, testing::Ne(std::nullopt));
  app.setSelection(*target);
  EditorShellTestAccess::CutSelectedShapesToClipboard(shell);
  ASSERT_TRUE(EditorShellTestAccess::FlushQueuedMutationAndRefreshOverlay(shell));
  EditorShellTestAccess::PasteShapesFromClipboard(shell, /*inFront=*/false);
  ASSERT_FALSE(EditorShellTestAccess::FlushQueuedMutationAndRefreshOverlay(shell));
}

bool IsDialogShown(const char* name) {
  const ImGuiWindow* dialog = ImGui::FindWindowByName(name);
  return dialog != nullptr && dialog->Active && !dialog->Hidden;
}

/// Run frames until the dialog \p name is drawn.
bool RunFramesUntilDialogShown(gui::EditorWindow& window, EditorShell& shell, const char* name) {
  for (const tests::HangGuard guard; guard.active();) {
    RunFrameWithMouse(window, shell, ImVec2(-1.0f, -1.0f), /*mouseDown=*/false);
    if (IsDialogShown(name)) {
      return true;
    }
  }
  return false;
}

/// Click the button at the bottom left of the dialog \p name.
void ClickFirstDialogButton(gui::EditorWindow& window, EditorShell& shell, const char* name) {
  const ImGuiWindow* dialog = ImGui::FindWindowByName(name);
  ASSERT_THAT(dialog, testing::NotNull());
  ClickAt(window, shell,
          ImVec2(dialog->Pos.x + dialog->WindowPadding.x + 8.0f,
                 dialog->Pos.y + dialog->Size.y - dialog->WindowPadding.y - 8.0f));
}

/// Draw only the paste message in one frame and return its text. ImGui hands a logged window to the
/// clipboard function when the window ends; this one keeps the system clipboard out of it.
std::string PasteErrorText(gui::EditorWindow& window, EditorShell& shell) {
  static std::string text;
  text.clear();
  window.beginFrame();
  ImGuiPlatformIO& platform = ImGui::GetPlatformIO();
  const auto setClipboardText = std::exchange(
      platform.Platform_SetClipboardTextFn, [](ImGuiContext*, const char* value) { text = value; });
  ImGui::LogToClipboard();
  EditorShellTestAccess::RenderPasteError(shell);
  ImGui::LogFinish();
  platform.Platform_SetClipboardTextFn = setClipboardText;
  window.endFrame();
  return text;
}

TEST(EditorShellTest, RefusedPasteAfterCutShowsTheReason) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kUnpastableSvg, "missing.svg"));
  ASSERT_TRUE(shell.valid());
  ASSERT_NO_FATAL_FAILURE(CutAndPasteUnpastableShape(window, shell));
  EXPECT_THAT(shell.nextIdleWakeSeconds(), testing::Optional(0.0f));

  // The first frame only measures the message, so it has to ask for the second one.
  RunFrameWithMouse(window, shell, ImVec2(-1.0f, -1.0f), /*mouseDown=*/false);
  EXPECT_THAT(EditorShellTestAccess::NextPasteErrorWake(shell), testing::Optional(0.0f));
  EXPECT_THAT(PasteErrorText(window, shell),
              testing::AllOf(testing::HasSubstr("missing element '#gone'"),
                             testing::HasSubstr("If you cut these shapes from this document, Undo "
                                                "can bring them back, after any later edits.")));
  EXPECT_TRUE(IsDialogShown("Paste Failed"));
  EXPECT_THAT(EditorShellTestAccess::NextPasteErrorWake(shell), testing::Eq(std::nullopt));

  ASSERT_NO_FATAL_FAILURE(ClickFirstDialogButton(window, shell, "Paste Failed"));
  RunFrameWithMouse(window, shell, ImVec2(-1.0f, -1.0f), /*mouseDown=*/false);
  EXPECT_FALSE(IsDialogShown("Paste Failed"));

  EditorApp& app = EditorShellTestAccess::App(shell);
  app.undo();
  std::ignore = app.flushFrame();
  EXPECT_THAT(app.document().document().querySelector("#target"), testing::Ne(std::nullopt));
}

struct OtherDialogCase {
  std::string_view testName;
  const char* dialog;
  void (*open)(EditorShell& shell);

  friend std::ostream& operator<<(std::ostream& os, const OtherDialogCase& test) {
    return os << test.testName;
  }
};

class RefusedPasteWaitsTest : public testing::TestWithParam<OtherDialogCase> {};

TEST_P(RefusedPasteWaitsTest, ForTheOtherDialog) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kUnpastableSvg, "missing.svg"));
  ASSERT_TRUE(shell.valid());
  ASSERT_NO_FATAL_FAILURE(CutAndPasteUnpastableShape(window, shell));
  GetParam().open(shell);

  ASSERT_TRUE(RunFramesUntilDialogShown(window, shell, GetParam().dialog));
  RunFrameWithMouse(window, shell, ImVec2(-1.0f, -1.0f), /*mouseDown=*/false);
  EXPECT_TRUE(IsDialogShown(GetParam().dialog));
  EXPECT_FALSE(IsDialogShown("Paste Failed"));
  EXPECT_THAT(EditorShellTestAccess::NextPasteErrorWake(shell), testing::Eq(std::nullopt));

  ASSERT_NO_FATAL_FAILURE(ClickFirstDialogButton(window, shell, GetParam().dialog));
  ASSERT_TRUE(RunFramesUntilDialogShown(window, shell, "Paste Failed"));
  EXPECT_FALSE(IsDialogShown(GetParam().dialog));

  ASSERT_NO_FATAL_FAILURE(ClickFirstDialogButton(window, shell, "Paste Failed"));
  RunFrameWithMouse(window, shell, ImVec2(-1.0f, -1.0f), /*mouseDown=*/false);
  EXPECT_FALSE(IsDialogShown("Paste Failed"));
  EXPECT_FALSE(IsDialogShown(GetParam().dialog));
}

INSTANTIATE_TEST_SUITE_P(
    Dialogs, RefusedPasteWaitsTest,
    testing::Values(OtherDialogCase{"RecordingNotice", "Session Recording",
                                    [](EditorShell& shell) {
                                      EditorShellTestAccess::SetSessionRecordingNotice(
                                          shell, "The recording reached its limit.");
                                    }},
                    OtherDialogCase{"DiscardChanges", "Discard changes?",
                                    [](EditorShell& shell) {
                                      EditorShellTestAccess::RequestNewDocument(shell);
                                    }}),
    [](const auto& info) { return std::string(info.param.testName); });

TEST(EditorShellTest, DeferredHistoryPreservesRepeatedCommands) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kInitialSvg, "initial.svg"));
  ASSERT_TRUE(shell.valid());
  EditorShellTestAccess::UseInMemoryShapeClipboard(shell);

  auto target = EditorShellTestAccess::App(shell).document().document().querySelector("#target");
  ASSERT_TRUE(target.has_value());
  EditorShellTestAccess::App(shell).setSelection(*target);
  EditorShellTestAccess::CopySelectedShapesToClipboard(shell);
  for (int i = 0; i < 2; ++i) {
    EditorShellTestAccess::PasteShapesFromClipboard(shell, /*inFront=*/false);
    ASSERT_TRUE(EditorShellTestAccess::FlushQueuedMutationAndRefreshOverlay(shell));
  }

  shell.renderWorkerForReplay().setReplayRenderDelayForTesting(std::chrono::milliseconds(200));
  RunFrameWithMouse(window, shell, ImVec2(-1.0f, -1.0f), /*mouseDown=*/false);
  ASSERT_TRUE(shell.renderWorkerForReplay().isBusy());

  EditorShellTestAccess::RequestUndo(shell);
  EditorShellTestAccess::RequestUndo(shell);
  EXPECT_EQ(EditorShellTestAccess::PendingHistoryActionCount(shell), 2u);
  ASSERT_TRUE(RunFramesUntilHistoryState(window, shell, HistoryAvailability::RedoOnly));
  EXPECT_EQ(EditorShellTestAccess::PendingHistoryActionCount(shell), 0u);

  ASSERT_TRUE(shell.renderWorkerForReplay().isBusy());
  EditorShellTestAccess::RequestRedo(shell);
  EditorShellTestAccess::RequestRedo(shell);
  EXPECT_EQ(EditorShellTestAccess::PendingHistoryActionCount(shell), 2u);
  ASSERT_TRUE(RunFramesUntilHistoryState(window, shell, HistoryAvailability::UndoOnly));
  EXPECT_EQ(EditorShellTestAccess::PendingHistoryActionCount(shell), 0u);
}

TEST(EditorShellTest, CompactSheetHeaderCloseButtonHidesPanel) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_TRUE(shell.valid());

  RunFrameWithMouse(window, shell, ImVec2(-1.0f, -1.0f), /*mouseDown=*/false);
  ASSERT_TRUE(EditorShellTestAccess::AdaptiveUiLayout(shell).compactTouch());
  EditorShellTestAccess::SetCompactPanelVisible(shell, true);
  RunFrameWithMouse(window, shell, ImVec2(-1.0f, -1.0f), /*mouseDown=*/false);
  EXPECT_TRUE(EditorShellTestAccess::CompactPanelVisible(shell));

  // INVARIANT: Aim for the header-height close control at the sheet's top-right content corner.
  // Its invisible hit box is inside the window padding.
  const EditorAdaptiveUiLayout& layout = EditorShellTestAccess::AdaptiveUiLayout(shell);
  const float headerHeight = std::max(44.0f, layout.toolButtonSize);
  const ImVec2 closeCenter(layout.panelX + layout.panelWidth - 8.0f - headerHeight * 0.5f,
                           layout.panelY + 8.0f + headerHeight * 0.5f);
  ClickAt(window, shell, closeCenter);
  EXPECT_FALSE(EditorShellTestAccess::CompactPanelVisible(shell))
      << "Clicking the sheet header's close button must hide the compact panel.";
}

TEST(EditorShellTest, ToolbarSwapUpdatesEverySelectedElementInOneUndoStep) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  const std::string source =
      R"(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64">)"
      R"(<rect id="first" x="4" y="4" width="24" height="24" style="opacity: 0.5" )"
      R"(fill="red" stroke="blue" stroke-width="2"/>)"
      R"(<rect id="second" x="36" y="4" width="24" height="24" )"
      R"(fill="green" stroke="black" stroke-width="2"/>)"
      R"(</svg>)";
  EditorShell shell(window, OptionsWithSource(source, "paint_swap_multi.svg"));
  ASSERT_EQ(shell.valid(), true);
  EditorApp& app = EditorShellTestAccess::App(shell);
  svg::SVGDocument& document = app.document().document();
  const auto first = document.querySelector("#first");
  const auto second = document.querySelector("#second");
  ASSERT_THAT(first, testing::Ne(std::nullopt));
  ASSERT_THAT(second, testing::Ne(std::nullopt));
  app.setSelection(std::vector<svg::SVGElement>{*first, *second});
  ASSERT_THAT(app.selectedElements(), testing::SizeIs(2));
  const svg::PaintServer firstFill = first->getComputedStyle().fill.get().value();
  const svg::PaintServer firstStroke = first->getComputedStyle().stroke.get().value();
  const std::string before(document.source());

  constexpr ImVec2 kCursor(20.0f, 40.0f);
  const auto layout = internal::ComputeFillStrokeWidgetLayout(kCursor, ImVec2(138.0f, 70.0f));
  const ImVec2 swapCenter((layout.swapMin.x + layout.swapMax.x) * 0.5f,
                          (layout.swapMin.y + layout.swapMax.y) * 0.5f);
  ClickToolbar(window, shell, kCursor, swapCenter);

  for (const svg::SVGElement& element : app.selectedElements()) {
    EXPECT_THAT(element.getComputedStyle().fill.get(), testing::Optional(firstStroke));
    EXPECT_THAT(element.getComputedStyle().stroke.get(), testing::Optional(firstFill));
  }
  const auto firstStyle = first->getAttribute("style");
  ASSERT_TRUE(firstStyle.has_value());
  EXPECT_THAT(std::string(*firstStyle), testing::HasSubstr("opacity: 0.5"));
  const std::string afterFirstSwap(document.source());
  EXPECT_NE(afterFirstSwap, before);
  ASSERT_TRUE(app.canUndo());
  ASSERT_TRUE(app.undoTimeline().nextUndoLabel().has_value());
  EXPECT_EQ(*app.undoTimeline().nextUndoLabel(), "Swap fill and stroke");

  ClickToolbar(window, shell, kCursor, swapCenter);
  for (const svg::SVGElement& element : app.selectedElements()) {
    EXPECT_THAT(element.getComputedStyle().fill.get(), testing::Optional(firstFill));
    EXPECT_THAT(element.getComputedStyle().stroke.get(), testing::Optional(firstStroke));
  }
  const std::string afterSecondSwap(document.source());
  EXPECT_NE(afterSecondSwap, afterFirstSwap);

  app.undo();
  app.flushFrame();
  EXPECT_EQ(document.source(), afterFirstSwap);
  app.undo();
  app.flushFrame();
  EXPECT_EQ(document.source(), before);
  app.redo();
  app.flushFrame();
  EXPECT_EQ(document.source(), afterFirstSwap);
  app.redo();
  app.flushFrame();
  EXPECT_EQ(document.source(), afterSecondSwap);
}

TEST(EditorShellTest, EyedropperShortcutRespectsTextInputAndRestoresPreviousTool) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "Hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_THAT(shell.valid(), testing::Eq(true));

  DriveGlobalShortcut(shell, {ImGuiKey_I}, /*ctrl=*/false, /*shift=*/false, /*super=*/false,
                      /*textInputActive=*/true);
  EXPECT_THAT(EditorShellTestAccess::ActiveToolIsSelect(shell), testing::Eq(true));
  ImGui::GetIO().WantTextInput = false;
  DriveGlobalShortcut(shell, {ImGuiKey_P});
  DriveGlobalShortcut(shell, {ImGuiKey_I});
  EXPECT_THAT(EditorShellTestAccess::ActiveToolIsEyedropper(shell), testing::Eq(true));
  DriveGlobalShortcut(shell, {ImGuiKey_Escape});
  EXPECT_THAT(EditorShellTestAccess::ActiveToolIsPen(shell), testing::Eq(true));

  DriveGlobalShortcut(shell, {ImGuiKey_I});
  DriveGlobalShortcut(shell, {ImGuiKey_V});
  EXPECT_THAT(EditorShellTestAccess::ActiveToolIsSelect(shell), testing::Eq(true));
}

TEST(EditorShellTest, ReplayToolSwitchCancelsEyedropperCapture) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "Hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_THAT(shell.valid(), testing::Eq(true));
  for (const std::string_view tool : {"pen", "text", "select"}) {
    ASSERT_THAT(EditorShellTestAccess::ArmEyedropper(shell, /*stroke=*/false), testing::Eq(true));
    ASSERT_THAT(EditorShellTestAccess::EyedropperCaptureEnabled(shell), testing::Eq(true));
    EditorShellTestAccess::ApplyReplayAction(shell,
                                             repro::ReproAction{
                                                 .kind = repro::ReproAction::Kind::SetActiveTool,
                                                 .tool = std::string(tool),
                                             });
    EXPECT_THAT(EditorShellTestAccess::EyedropperCaptureEnabled(shell), testing::Eq(false));
    EXPECT_THAT(EditorShellTestAccess::ActiveToolIsEyedropper(shell), testing::Eq(false));
  }
}

TEST(EditorShellTest, DeferredRenderRegistersWarmupReleaseWake) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "Hidden editor window is unavailable on this host";
  }
  std::atomic<int> wakes = 0;
  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_TRUE(shell.valid());
  auto& renderer = shell.renderWorkerForReplay();
  renderer.setWakeCallback([&] { ++wakes; });
  renderer.stageCompositorWarmupForTesting(/*pending=*/false, /*active=*/true);
  EditorShellTestAccess::SetRequestRenderAtEndOfFrame(shell);
  EditorShellTestAccess::ApplyDeferredRenderRequest(shell);
  EXPECT_TRUE(EditorShellTestAccess::RequestRenderAtEndOfFrame(shell));
  EXPECT_EQ(wakes.load(), 0);
  renderer.completeCompositorWarmupForTesting();
  EXPECT_EQ(wakes.load(), 1)
      << "The shell must register its retained render demand before waiting for warmup.";
}

TEST(EditorShellTest, ViewportDeadlineRegistersWarmupWakeWithoutPendingRenderRequest) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "Hidden editor window is unavailable on this host";
  }
  std::atomic<int> wakes = 0;
  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_TRUE(shell.valid());
  auto& renderer = shell.renderWorkerForReplay();
  renderer.setWakeCallback([&] { ++wakes; });
  EditorShellTestAccess::ClearRequestRenderAtEndOfFrame(shell);
  EditorShellTestAccess::ExpireViewportSettleWake(shell);
  renderer.stageCompositorWarmupForTesting(/*pending=*/false, /*active=*/true);
  EXPECT_TRUE(EditorShellTestAccess::Coordinator(shell).hasPendingViewportSettle());
  EXPECT_EQ(EditorShellTestAccess::ViewportRenderWake(shell), std::nullopt);
  EXPECT_EQ(EditorShellTestAccess::ViewportRenderWake(shell), std::nullopt);
  EXPECT_FALSE(EditorShellTestAccess::RequestRenderAtEndOfFrame(shell));
  EXPECT_EQ(wakes.load(), 0);
  renderer.completeCompositorWarmupForTesting();
  EXPECT_EQ(wakes.load(), 1)
      << "Hiding the deadline behind warmup must register one wake before the host parks.";
  EXPECT_THAT(EditorShellTestAccess::ViewportRenderWake(shell),
              testing::Optional(testing::Eq(0.0f)));
  EditorShellTestAccess::QueueIdleRenderRefresh(shell);
  EXPECT_TRUE(EditorShellTestAccess::RequestRenderAtEndOfFrame(shell));
}

TEST(EditorShellTest, IdleViewportSettleWakeQueuesRenderAndWaitsBehindPicker) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "Hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_TRUE(shell.valid());
  EditorShellTestAccess::ClearRequestRenderAtEndOfFrame(shell);
  EditorShellTestAccess::ExpireViewportSettleWake(shell);
  ASSERT_THAT(shell.nextIdleWakeSeconds(), testing::Optional(testing::Eq(0.0f)));
  EditorShellTestAccess::QueueIdleRenderRefresh(shell);
  EXPECT_TRUE(EditorShellTestAccess::RequestRenderAtEndOfFrame(shell));

  EditorShellTestAccess::ClearRequestRenderAtEndOfFrame(shell);
  EditorShellTestAccess::SetShowSamplePicker(shell, true);
  EXPECT_EQ(EditorShellTestAccess::ViewportRenderWake(shell), std::nullopt);
  EditorShellTestAccess::SetShowSamplePicker(shell, false);
  EXPECT_THAT(EditorShellTestAccess::ViewportRenderWake(shell),
              testing::Optional(testing::Eq(0.0f)));
}

TEST(EditorShellTest, IdleOverviewInfillQueuesRenderRefresh) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "Hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_THAT(shell.valid(), testing::IsTrue());
  EditorShellTestAccess::ClearRequestRenderAtEndOfFrame(shell);
  EditorShellTestAccess::PrepareZoomedOverviewInfillWithoutOverview(shell);
  ASSERT_THAT(EditorShellTestAccess::NeedsOverviewInfill(shell), testing::IsTrue());
  EditorShellTestAccess::QueueIdleRenderRefresh(shell);
  EXPECT_THAT(EditorShellTestAccess::RequestRenderAtEndOfFrame(shell), testing::IsTrue());
}

TEST(EditorShellTest, IdleEyedropperArmingAndCanvasCommitWakeDispatchRender) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "Hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_THAT(shell.valid(), testing::Eq(true));
  RunFrameWithMouse(window, shell, ImVec2(-1.0f, -1.0f), false);
  ASSERT_TRUE(tests::WaitForNoRenderInFlight(shell.renderWorkerForReplay()));
  RunFrameWithMouse(window, shell, ImVec2(-1.0f, -1.0f), false);
  EditorShellTestAccess::ClearRequestRenderAtEndOfFrame(shell);

  ASSERT_THAT(EditorShellTestAccess::ArmEyedropper(shell, /*stroke=*/false), testing::Eq(true));
  EXPECT_THAT(EditorShellTestAccess::RequestRenderAtEndOfFrame(shell), testing::Eq(true))
      << "Arming on an idle canvas must submit the first capture without another input event.";
  const DocumentPixelCapture* capture = WaitForDocumentPixelCapture(window, shell);
  ASSERT_NE(capture, nullptr) << "The idle arm did not produce a document pixel capture.";

  // INVARIANT: Simulate the next idle frame with the one-shot capture flag already consumed.
  ASSERT_TRUE(tests::WaitForNoRenderInFlight(shell.renderWorkerForReplay()));
  EditorShellTestAccess::ClearRequestRenderAtEndOfFrame(shell);
  ASSERT_THAT(EditorShellTestAccess::RequestRenderAtEndOfFrame(shell), testing::Eq(false));
  EditorShellTestAccess::SetExpiredEyedropperCanvasCommitWake(shell);
  ASSERT_THAT(shell.nextIdleWakeSeconds(), testing::Optional(testing::Eq(0.0f)));
  RunFrameWithMouse(window, shell, ImVec2(-1.0f, -1.0f), false);
  EXPECT_THAT(EditorShellTestAccess::EyedropperCanvasCommitWakePending(shell), testing::Eq(false))
      << "A timer-driven idle frame must reach RenderCoordinator::maybeRequestRender.";
  shell.renderWorkerForReplay().cancelInFlight();
  ASSERT_TRUE(tests::WaitForNoRenderInFlight(shell.renderWorkerForReplay()));
}

TEST(EditorShellTest, CancelledIdleEyedropperCaptureRepostsThroughShellFrame) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "Hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_THAT(shell.valid(), testing::Eq(true));
  RunFrameWithMouse(window, shell, ImVec2(-1.0f, -1.0f), false);
  ASSERT_TRUE(tests::WaitForNoRenderInFlight(shell.renderWorkerForReplay()));
  RunFrameWithMouse(window, shell, ImVec2(-1.0f, -1.0f), false);
  ASSERT_THAT(EditorShellTestAccess::ArmEyedropper(shell, /*stroke=*/false), testing::Eq(true));
  const DocumentPixelCapture* capture = WaitForDocumentPixelCapture(window, shell);
  ASSERT_NE(capture, nullptr);

  EditorShellTestAccess::RestartEyedropperCapture(shell);
  EditorShellTestAccess::ClearRequestRenderAtEndOfFrame(shell);
  shell.renderWorkerForReplay().setReplayRenderDelayForTesting(std::chrono::milliseconds(500));
  RunFrameWithMouse(window, shell, ImVec2(-1.0f, -1.0f), false);
  ASSERT_THAT(EditorShellTestAccess::EyedropperCaptureRequestPending(shell), testing::Eq(true));
  ASSERT_THAT(EditorShellTestAccess::RendererBusy(shell), testing::Eq(true));

  shell.renderWorkerForReplay().cancelInFlight();
  ASSERT_TRUE(tests::WaitForNoRenderInFlight(shell.renderWorkerForReplay()));
  RunFrameWithMouse(window, shell, ImVec2(-1.0f, -1.0f), false);
  EXPECT_THAT(EditorShellTestAccess::RendererBusy(shell), testing::Eq(true))
      << "A cancelled same-identity capture must repost from the completion-woken shell frame.";
  ASSERT_TRUE(tests::WaitForNoRenderInFlight(shell.renderWorkerForReplay()));
  RunFrameWithMouse(window, shell, ImVec2(-1.0f, -1.0f), false);
  EXPECT_NE(EditorShellTestAccess::PixelCapture(shell), nullptr);
}

TEST(EditorShellTest, ToolPaletteButtonsReachTheCenteredBottomEdge) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "Hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_THAT(shell.valid(), testing::Eq(true));

  constexpr ImVec2 kPaneOrigin(0.0f, 0.0f);
  constexpr ImVec2 kContentRegion(640.0f, 480.0f);
  const Box2d palette =
      EditorShellTestAccess::ToolPaletteScreenRect(shell, kPaneOrigin, kContentRegion);
  const float buttonSize = EditorShellTestAccess::AdaptiveUiLayout(shell).toolButtonSize;
  ASSERT_THAT(buttonSize, testing::Lt(44.0f));
  const float paletteCenterY =
      (static_cast<float>(palette.topLeft.y) + static_cast<float>(palette.bottomRight.y)) * 0.5f;
  const float penButtonCenterX =
      static_cast<float>(palette.topLeft.x) + 8.0f + (buttonSize + 4.0f) + buttonSize * 0.5f;
  const ImVec2 abovePenButton(penButtonCenterX, paletteCenterY - buttonSize * 0.5f - 2.0f);
  const ImVec2 penButtonNearBottom(penButtonCenterX, paletteCenterY + buttonSize * 0.5f - 2.0f);

  RenderToolPaletteFrame(window, shell, kPaneOrigin, kContentRegion, abovePenButton, false);
  RenderToolPaletteFrame(window, shell, kPaneOrigin, kContentRegion, abovePenButton, true);
  RenderToolPaletteFrame(window, shell, kPaneOrigin, kContentRegion, abovePenButton, false);
  EXPECT_THAT(EditorShellTestAccess::ActiveToolIsSelect(shell), testing::Eq(true));

  RenderToolPaletteFrame(window, shell, kPaneOrigin, kContentRegion, penButtonNearBottom, false);
  RenderToolPaletteFrame(window, shell, kPaneOrigin, kContentRegion, penButtonNearBottom, true);
  RenderToolPaletteFrame(window, shell, kPaneOrigin, kContentRegion, penButtonNearBottom, false);
  EXPECT_THAT(EditorShellTestAccess::ActiveToolIsPen(shell), testing::Eq(true));
}

TEST(EditorShellTest, SelectionFlyoutSwitchesBetweenBothArrows) {
  gui::EditorWindow window(TestWindowOptions({
      .title = "Selection tool flyout",
      .initialWidth = 640,
      .initialHeight = 480,
      .forceOffscreenRenderTarget = true,
      .enableFramebufferReadback = true,
  }));
  ASSERT_TRUE(window.valid());
  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  const ImVec2 origin(0, 0);
  const ImVec2 region(640, 480);
  const Box2d palette = EditorShellTestAccess::ToolPaletteScreenRect(shell, origin, region);
  const float size = EditorShellTestAccess::AdaptiveUiLayout(shell).toolButtonSize;
  const ImVec2 corner(
      static_cast<float>(palette.topLeft.x) + 8.0f + size - 5.0f,
      static_cast<float>((palette.topLeft.y + palette.bottomRight.y) * 0.5) + size * 0.5f - 5.0f);
  const auto click = [&](const ImVec2& position) {
    for (bool down : {false, true, false}) {
      RenderToolPaletteFrame(window, shell, origin, region, position, down);
    }
  };

  RenderToolPaletteFrame(window, shell, origin, region, ImVec2(-100, -100), false);
  click(corner);
  ExpectPresentationSlot(window);
  RenderToolPaletteFrame(window, shell, origin, region, corner, false, "selection-flyout.png");
  auto first = CurrentPopupFirstButtonCenter();
  ASSERT_THAT(first, testing::Ne(std::nullopt));
  click(ImVec2(first->x, first->y + size + ImGui::GetStyle().ItemSpacing.y));
  EXPECT_TRUE(EditorShellTestAccess::ActiveToolIsDirectSelect(shell));
  EXPECT_THAT(CurrentPopupFirstButtonCenter(), testing::Eq(std::nullopt));

  click(corner);
  RenderToolPaletteFrame(window, shell, origin, region, corner, false);
  first = CurrentPopupFirstButtonCenter();
  ASSERT_THAT(first, testing::Ne(std::nullopt));
  click(*first);
  EXPECT_TRUE(EditorShellTestAccess::ActiveToolIsSelect(shell));
}

TEST(EditorShellTest, ShapeToolShortcutsActivateEachShapeTool) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_TRUE(shell.valid());

  DriveGlobalShortcut(shell, {ImGuiKey_M});
  EXPECT_EQ(EditorShellTestAccess::ActiveTool(shell), ToolId::Rectangle);
  DriveGlobalShortcut(shell, {ImGuiKey_L});
  EXPECT_EQ(EditorShellTestAccess::ActiveTool(shell), ToolId::Ellipse);
  DriveGlobalShortcut(shell, {ImGuiKey_Backslash});
  EXPECT_EQ(EditorShellTestAccess::ActiveTool(shell), ToolId::Line);
  DriveGlobalShortcut(shell, {ImGuiMod_Alt, ImGuiKey_M});
  EXPECT_EQ(EditorShellTestAccess::ActiveTool(shell), ToolId::Line)
      << "Option suppresses the shape shortcuts like every other tool shortcut";
}

// The shape slot shows the shape tool used last, and its flyout chooses among all three.
TEST(EditorShellTest, ShapeSlotShowsTheLastUsedToolAndItsFlyoutSwitchesTools) {
  gui::EditorWindow window(TestWindowOptions({
      .title = "Shape tool flyout",
      .initialWidth = 640,
      .initialHeight = 480,
      .forceOffscreenRenderTarget = true,
      .enableFramebufferReadback = true,
  }));
  ASSERT_TRUE(window.valid());
  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  const ImVec2 origin(0, 0);
  const ImVec2 region(640, 480);
  const float size = EditorShellTestAccess::AdaptiveUiLayout(shell).toolButtonSize;
  const ImVec2 center = ToolbarSlotCenter(shell, origin, region, ToolbarSlot::Shape);
  const ImVec2 corner(center.x + size * 0.5f - 5.0f, center.y + size * 0.5f - 5.0f);
  const auto click = [&](const ImVec2& position) {
    for (bool down : {false, true, false}) {
      RenderToolPaletteFrame(window, shell, origin, region, position, down);
    }
  };
  RenderToolPaletteFrame(window, shell, origin, region, ImVec2(-100, -100), false);

  click(center);
  EXPECT_EQ(EditorShellTestAccess::ActiveTool(shell), ToolId::Rectangle)
      << "the slot starts on its first tool";
  DriveGlobalShortcut(shell, {ImGuiKey_Backslash});
  DriveGlobalShortcut(shell, {ImGuiKey_V});
  RenderToolPaletteFrame(window, shell, origin, region, ImVec2(-100, -100), false);
  ASSERT_EQ(EditorShellTestAccess::ActiveTool(shell), ToolId::Select);
  click(center);
  EXPECT_EQ(EditorShellTestAccess::ActiveTool(shell), ToolId::Line)
      << "the slot shows and activates the shape tool used last";

  click(corner);
  RenderToolPaletteFrame(window, shell, origin, region, corner, false, "shape-flyout.png");
  const std::optional<ImVec2> first = CurrentPopupFirstButtonCenter();
  ASSERT_THAT(first, testing::Ne(std::nullopt));
  click(ImVec2(first->x, first->y + size + ImGui::GetStyle().ItemSpacing.y));
  EXPECT_EQ(EditorShellTestAccess::ActiveTool(shell), ToolId::Ellipse);
  EXPECT_THAT(CurrentPopupFirstButtonCenter(), testing::Eq(std::nullopt));
}

/// \p text with every whitespace character removed.
std::string WithoutWhitespace(std::string_view text) {
  std::string out;
  for (const char c : text) {
    if (std::isspace(static_cast<unsigned char>(c)) == 0) {
      out.push_back(c);
    }
  }
  return out;
}

/// Apply one replayed pointer step in document space, then let the renderer settle.
void ApplyReplayPointer(EditorShell& shell, const EditorShellDocumentReplayInput& input) {
  shell.queueDocumentSpaceReplayInputForTesting(input);
  EditorShellTestAccess::ApplyPendingDocumentSpaceReplayInput(shell);
  ASSERT_TRUE(tests::WaitForNoRenderInFlight(shell.renderWorkerForReplay()));
}

// A replayed rectangle drag creates one element and one undo step; Escape during a second drag
// leaves the document unchanged.
TEST(EditorShellTest, ShapeDragCreatesOneUndoableElementAndEscapeCancels) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_TRUE(shell.valid());
  EditorApp& app = EditorShellTestAccess::App(shell);
  const std::string before(app.document().document().source());

  DriveGlobalShortcut(shell, {ImGuiKey_M});
  ApplyReplayPointer(
      shell, {.documentPoint = Vector2d(60, 20), .leftMouseDown = true, .leftMousePressed = true});
  for (const Vector2d& point : {Vector2d(80, 35), Vector2d(100, 50)}) {
    ApplyReplayPointer(shell, {.documentPoint = point, .leftMouseDown = true});
  }
  ApplyReplayPointer(shell, {.documentPoint = Vector2d(100, 50), .leftMouseReleased = true});

  const std::string drawn(app.document().document().source());
  EXPECT_THAT(
      drawn,
      testing::AllOf(testing::HasSubstr(R"( x="60")"), testing::HasSubstr(R"( y="20")"),
                     testing::HasSubstr(R"( width="40")"), testing::HasSubstr(R"( height="30")")));
  ASSERT_EQ(app.undoTimeline().entryCount(), 1u);
  EXPECT_EQ(EditorShellTestAccess::ActiveTool(shell), ToolId::Rectangle);

  ApplyReplayPointer(
      shell, {.documentPoint = Vector2d(10, 10), .leftMouseDown = true, .leftMousePressed = true});
  ApplyReplayPointer(shell, {.documentPoint = Vector2d(40, 40), .leftMouseDown = true});
  DriveGlobalShortcut(shell, {ImGuiKey_Escape});
  ApplyReplayPointer(shell, {.documentPoint = Vector2d(40, 40), .leftMouseReleased = true});
  // Removing the element leaves the blank line its insertion indented, as every element delete
  // does, so compare the source without whitespace.
  EXPECT_EQ(WithoutWhitespace(app.document().document().source()), WithoutWhitespace(drawn));
  EXPECT_EQ(app.undoTimeline().entryCount(), 1u);

  app.undo();
  app.flushFrame();
  EXPECT_EQ(std::string(app.document().document().source()), before);
}

/// Press the rectangle tool at document (60, 20) and drag it to (100, 50) with replayed input.
void BeginReplayedRectangleDrag(EditorShell& shell) {
  DriveGlobalShortcut(shell, {ImGuiKey_M});
  ApplyReplayPointer(
      shell, {.documentPoint = Vector2d(60, 20), .leftMouseDown = true, .leftMousePressed = true});
  ApplyReplayPointer(shell, {.documentPoint = Vector2d(100, 50), .leftMouseDown = true});
  ASSERT_TRUE(EditorShellTestAccess::ToolDragActive(shell));
}

// Undo during a shape drag finishes the shape first, so it undoes the shape, and the rest of the
// drag writes nothing.
TEST(EditorShellTest, UndoDuringAShapeDragUndoesTheFinishedShape) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_TRUE(shell.valid());
  EditorApp& app = EditorShellTestAccess::App(shell);
  const std::string before(app.document().document().source());

  BeginReplayedRectangleDrag(shell);
  DriveGlobalShortcut(shell, {ImGuiKey_Z}, /*ctrl=*/true);
  EXPECT_FALSE(EditorShellTestAccess::ToolDragActive(shell));
  ApplyReplayPointer(shell, {.documentPoint = Vector2d(110, 70), .leftMouseDown = true});
  ApplyReplayPointer(shell, {.documentPoint = Vector2d(110, 70), .leftMouseReleased = true});
  app.flushFrame();

  EXPECT_EQ(std::string(app.document().document().source()), before);
  ASSERT_TRUE(app.canRedo());
  app.redo();
  app.flushFrame();
  EXPECT_THAT(
      std::string(app.document().document().source()),
      testing::AllOf(testing::HasSubstr(R"( width="40")"), testing::HasSubstr(R"( height="30")")));
}

// Cut during a shape drag finishes the shape first and cuts it, and the rest of the drag does not
// bring it back.
TEST(EditorShellTest, CutDuringAShapeDragCutsTheFinishedShape) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_TRUE(shell.valid());
  EditorShellTestAccess::UseInMemoryShapeClipboard(shell);
  EditorApp& app = EditorShellTestAccess::App(shell);
  const std::string before(app.document().document().source());

  BeginReplayedRectangleDrag(shell);
  DriveGlobalShortcut(shell, {ImGuiKey_X}, /*ctrl=*/true);
  EXPECT_FALSE(EditorShellTestAccess::ToolDragActive(shell));
  EXPECT_THAT(EditorShellTestAccess::ShapeClipboardText(shell),
              testing::HasSubstr(R"( width="40")"));
  ApplyReplayPointer(shell, {.documentPoint = Vector2d(110, 70), .leftMouseDown = true});
  ApplyReplayPointer(shell, {.documentPoint = Vector2d(110, 70), .leftMouseReleased = true});
  app.flushFrame();

  EXPECT_EQ(WithoutWhitespace(app.document().document().source()), WithoutWhitespace(before));
  EXPECT_EQ(app.undoTimeline().entryCount(), 2u) << "the shape, then the cut";
}

// Undo while the pen is drafting a resumed path ends the pen session through its normal finish
// first, so undo removes the whole session and redo brings it back, and the draft does not write
// into the restored document.
TEST(EditorShellTest, UndoWhileThePenDraftsAResumedPathUndoesTheWholeSession) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }
  EditorShell shell(
      window,
      OptionsWithSource(R"(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">)"
                        R"(<path id="p" d="M 10 20 L 50 20" fill="none" stroke="black"/></svg>)"));
  ASSERT_TRUE(shell.valid());
  EditorApp& app = EditorShellTestAccess::App(shell);
  const std::string before(app.document().document().source());
  app.setSelection(*app.document().document().querySelector("#p"));
  DriveGlobalShortcut(shell, {ImGuiKey_P});
  const auto click = [&shell](const Vector2d& point) {
    ApplyReplayPointer(shell,
                       {.documentPoint = point, .leftMouseDown = true, .leftMousePressed = true});
    ApplyReplayPointer(shell, {.documentPoint = point, .leftMouseReleased = true});
  };
  click(Vector2d(50, 20));
  ASSERT_TRUE(EditorShellTestAccess::PenIsDrafting(shell)) << "the endpoint resumes the path";
  click(Vector2d(50, 60));
  click(Vector2d(80, 60));

  DriveGlobalShortcut(shell, {ImGuiKey_Z}, /*ctrl=*/true);
  app.flushFrame();

  EXPECT_FALSE(EditorShellTestAccess::PenIsDrafting(shell));
  EXPECT_EQ(std::string(app.document().document().source()), before);
  ASSERT_TRUE(app.canRedo()) << "the session is one undone step";
  app.redo();
  app.flushFrame();
  EXPECT_THAT(app.document().document().querySelector("#p")->getAttribute("d"),
              testing::Optional(testing::Eq(RcString("M 10 20 L 50 20 L 50 60 L 80 60"))));
}

// Redo during a shape drag does nothing: finishing the shape would record an undo step and so
// clear the very redo history the press asked for.
TEST(EditorShellTest, RedoDuringAShapeDragDoesNothing) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_TRUE(shell.valid());
  EditorApp& app = EditorShellTestAccess::App(shell);
  BeginReplayedRectangleDrag(shell);
  ApplyReplayPointer(shell, {.documentPoint = Vector2d(100, 50), .leftMouseReleased = true});
  app.flushFrame();
  DriveGlobalShortcut(shell, {ImGuiKey_Z}, /*ctrl=*/true);
  app.flushFrame();
  ASSERT_TRUE(app.canRedo());

  BeginReplayedRectangleDrag(shell);
  DriveGlobalShortcut(shell, {ImGuiKey_Z}, /*ctrl=*/true, /*shift=*/true);

  EXPECT_TRUE(EditorShellTestAccess::ToolDragActive(shell));
  EXPECT_TRUE(app.canRedo());
}

// Redo while the pen drafts does nothing, for the same reason.
TEST(EditorShellTest, RedoWhileThePenDraftsDoesNothing) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }
  EditorShell shell(
      window,
      OptionsWithSource(R"(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">)"
                        R"(<path id="p" d="M 10 20 L 50 20" fill="none" stroke="black"/></svg>)"));
  ASSERT_TRUE(shell.valid());
  EditorApp& app = EditorShellTestAccess::App(shell);
  app.setSelection(*app.document().document().querySelector("#p"));
  DriveGlobalShortcut(shell, {ImGuiKey_P});
  const auto click = [&shell](const Vector2d& point) {
    ApplyReplayPointer(shell,
                       {.documentPoint = point, .leftMouseDown = true, .leftMousePressed = true});
    ApplyReplayPointer(shell, {.documentPoint = point, .leftMouseReleased = true});
  };
  click(Vector2d(50, 20));
  click(Vector2d(50, 60));
  DriveGlobalShortcut(shell, {ImGuiKey_Z}, /*ctrl=*/true);
  app.flushFrame();
  ASSERT_TRUE(app.canRedo());

  app.setSelection(*app.document().document().querySelector("#p"));
  click(Vector2d(50, 20));
  click(Vector2d(80, 60));
  ASSERT_TRUE(EditorShellTestAccess::PenIsDrafting(shell));
  DriveGlobalShortcut(shell, {ImGuiKey_Z}, /*ctrl=*/true, /*shift=*/true);

  EXPECT_TRUE(EditorShellTestAccess::PenIsDrafting(shell));
  EXPECT_TRUE(app.canRedo());
}

// Undo with a one-anchor pen draft discards the draft, which records nothing, and that is all the
// press does: the earlier, unrelated entry stays.
TEST(EditorShellTest, UndoWithAOneAnchorPenDraftOnlyDiscardsTheDraft) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_TRUE(shell.valid());
  EditorApp& app = EditorShellTestAccess::App(shell);
  BeginReplayedRectangleDrag(shell);
  ApplyReplayPointer(shell, {.documentPoint = Vector2d(100, 50), .leftMouseReleased = true});
  app.flushFrame();
  const std::string drawn(app.document().document().source());

  DriveGlobalShortcut(shell, {ImGuiKey_P});
  ApplyReplayPointer(
      shell, {.documentPoint = Vector2d(5, 75), .leftMouseDown = true, .leftMousePressed = true});
  ApplyReplayPointer(shell, {.documentPoint = Vector2d(5, 75), .leftMouseReleased = true});
  ASSERT_TRUE(EditorShellTestAccess::PenIsDrafting(shell));
  DriveGlobalShortcut(shell, {ImGuiKey_Z}, /*ctrl=*/true);
  app.flushFrame();

  EXPECT_FALSE(EditorShellTestAccess::PenIsDrafting(shell));
  // Removing the path leaves the blank line its insertion indented, as every element delete does.
  EXPECT_EQ(WithoutWhitespace(app.document().document().source()), WithoutWhitespace(drawn));
  EXPECT_FALSE(app.canRedo());
}

// A shape drag in a document with CRLF line endings and tabs, with the source pane open and clean,
// runs through full frames to the last pointer position: the source sync of its own edits never
// replaces the document, which would end the drag.
TEST(EditorShellTest, ShapeDragInACrlfTabbedDocumentFollowsThePointerToTheEnd) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }
  EditorShell shell(
      window,
      OptionsWithSource("<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"120\" height=\"80\" "
                        "viewBox=\"0 0 120 80\">\r\n\t<rect id=\"target\" x=\"10\" y=\"12\" "
                        "width=\"40\" height=\"24\" fill=\"#3366cc\"/>\r\n</svg>\r\n"));
  ASSERT_TRUE(shell.valid());
  EditorApp& app = EditorShellTestAccess::App(shell);
  EditorShellTestAccess::SetSourcePaneVisible(shell, true);
  RunIdleFramesToQuiescence(window, shell, 3);
  ASSERT_FALSE(EditorShellTestAccess::SourceTextSyncPending(shell)) << "the pane starts clean";
  DriveGlobalShortcut(shell, {ImGuiKey_M});
  const std::size_t history = app.undoTimeline().entryCount();
  const std::uint64_t generation = app.document().documentGeneration();
  const auto frame = [&](const Vector2d& documentPoint, bool down) {
    const Vector2d screen = shell.viewportForReadback().documentToScreen(documentPoint);
    RunFrameWithMouse(window, shell,
                      ImVec2(static_cast<float>(screen.x), static_cast<float>(screen.y)), down);
  };

  frame(Vector2d(60, 20), false);
  frame(Vector2d(60, 20), true);
  for (const Vector2d& point :
       {Vector2d(70, 25), Vector2d(80, 35), Vector2d(90, 45), Vector2d(100, 50)}) {
    frame(point, true);
    ASSERT_TRUE(EditorShellTestAccess::ToolDragActive(shell)) << "the drag ended early";
  }
  frame(Vector2d(100, 50), false);
  RunIdleFramesToQuiescence(window, shell, 3);

  EXPECT_FALSE(EditorShellTestAccess::ToolDragActive(shell));
  EXPECT_EQ(app.document().documentGeneration(), generation) << "no reparse during the drag";
  const std::string source(app.document().document().source());
  EXPECT_THAT(
      source,
      testing::AllOf(testing::HasSubstr(R"( x="60")"), testing::HasSubstr(R"( y="20")"),
                     testing::HasSubstr(R"( width="40")"), testing::HasSubstr(R"( height="30")")));
  EXPECT_EQ(app.undoTimeline().entryCount(), history + 1);
}

/// Load a source with the pane open, apply one source-pane edit, then type a second edit that the
/// typing throttle still holds back (no frame has run since).
void TypeHeldBackSourceEdit(gui::EditorWindow& window, EditorShell& shell) {
  EditorShellTestAccess::SetSourcePaneVisible(shell, true);
  RunIdleFramesToQuiescence(window, shell, 2);
  TextEditor& source = EditorShellTestAccess::Source(shell);
  std::string text = source.getText();
  ASSERT_THAT(text, testing::HasSubstr("#3366cc"));
  const std::size_t fill = text.find("#3366cc");
  text.replace(fill, 7, "#00aa00");
  source.setText(text);
  RunIdleFramesToQuiescence(window, shell, 2);
  text.replace(fill, 7, "#aa0000");
  source.setText(text);
  ASSERT_TRUE(EditorShellTestAccess::SourceTextSyncPending(shell));
}

// Text typed in the source pane but held back by the typing throttle is applied before a shape
// drag starts, so undoing the shape keeps the text edit.
TEST(EditorShellTest, ShapeDragAppliesHeldBackSourceTextFirst) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_TRUE(shell.valid());
  EditorApp& app = EditorShellTestAccess::App(shell);
  ASSERT_NO_FATAL_FAILURE(TypeHeldBackSourceEdit(window, shell));

  BeginReplayedRectangleDrag(shell);
  ApplyReplayPointer(shell, {.documentPoint = Vector2d(100, 50), .leftMouseReleased = true});
  RunIdleFramesToQuiescence(window, shell, 2);
  ASSERT_THAT(std::string(app.document().document().source()),
              testing::AllOf(testing::HasSubstr("#aa0000"), testing::HasSubstr(R"( height="30")")));

  DriveGlobalShortcut(shell, {ImGuiKey_Z}, /*ctrl=*/true);
  RunIdleFramesToQuiescence(window, shell, 2);
  const std::string source(app.document().document().source());
  EXPECT_THAT(source, testing::HasSubstr("#aa0000")) << "the text edit survives the undo";
  EXPECT_THAT(source, testing::Not(testing::HasSubstr(R"( height="30")")));
}

// The same for a pen path, whose session captures the document when it starts.
TEST(EditorShellTest, PenPathAppliesHeldBackSourceTextFirst) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_TRUE(shell.valid());
  EditorApp& app = EditorShellTestAccess::App(shell);
  ASSERT_NO_FATAL_FAILURE(TypeHeldBackSourceEdit(window, shell));

  DriveGlobalShortcut(shell, {ImGuiKey_P});
  for (const Vector2d& point : {Vector2d(60, 20), Vector2d(100, 50)}) {
    ApplyReplayPointer(shell,
                       {.documentPoint = point, .leftMouseDown = true, .leftMousePressed = true});
    ApplyReplayPointer(shell, {.documentPoint = point, .leftMouseReleased = true});
  }
  DriveGlobalShortcut(shell, {ImGuiKey_Enter});
  RunIdleFramesToQuiescence(window, shell, 2);
  ASSERT_THAT(std::string(app.document().document().source()),
              testing::AllOf(testing::HasSubstr("#aa0000"), testing::HasSubstr("<path")));

  DriveGlobalShortcut(shell, {ImGuiKey_Z}, /*ctrl=*/true);
  RunIdleFramesToQuiescence(window, shell, 2);
  const std::string source(app.document().document().source());
  EXPECT_THAT(source, testing::HasSubstr("#aa0000")) << "the text edit survives the undo";
  EXPECT_THAT(source, testing::Not(testing::HasSubstr("<path")));
}

/// Open an undo gesture holding one applied fill edit on #target, as a paint popup slider leaves
/// it when the slider is released while the renderer is busy and its end waits for an idle frame.
void OpenDeferredPaintGesture(gui::EditorWindow& window, EditorShell& shell) {
  EditorApp& app = EditorShellTestAccess::App(shell);
  const auto target = app.document().document().querySelector("#target");
  ASSERT_THAT(target, testing::Optional(testing::_));
  app.setSelection(*target);
  app.beginUndoGesture("Fill color");
  ASSERT_TRUE(app.setStylePropertyOnSelection("fill", "#00aa00"));
  RunIdleFramesToQuiescence(window, shell, 2);
  ASSERT_TRUE(app.undoGestureOpen());
}

/// Whether #target carries the fill the deferred paint gesture applied.
bool TargetHasGestureFill(EditorApp& app) {
  const auto target = app.document().document().querySelector("#target");
  const auto style = target.has_value() ? target->getAttribute("style") : std::nullopt;
  return style.has_value() && std::string(*style).find("#00aa00") != std::string::npos;
}

/// Undo once with the shortcut and settle.
void UndoOnce(gui::EditorWindow& window, EditorShell& shell) {
  DriveGlobalShortcut(shell, {ImGuiKey_Z}, /*ctrl=*/true);
  RunIdleFramesToQuiescence(window, shell, 2);
}

// A shape drawn while a paint gesture's end is still deferred gets its own undo step: the press
// records the gesture first, so one undo removes only the shape.
TEST(EditorShellTest, ShapeDragDuringADeferredPaintGestureIsItsOwnUndoStep) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_TRUE(shell.valid());
  EditorApp& app = EditorShellTestAccess::App(shell);
  ASSERT_NO_FATAL_FAILURE(OpenDeferredPaintGesture(window, shell));

  BeginReplayedRectangleDrag(shell);
  EXPECT_FALSE(app.undoGestureOpen());
  ApplyReplayPointer(shell, {.documentPoint = Vector2d(100, 50), .leftMouseReleased = true});
  RunIdleFramesToQuiescence(window, shell, 2);
  ASSERT_THAT(std::string(app.document().document().source()),
              testing::HasSubstr(R"( height="30")"));

  UndoOnce(window, shell);
  EXPECT_THAT(std::string(app.document().document().source()),
              testing::Not(testing::HasSubstr(R"( height="30")")));
  EXPECT_TRUE(TargetHasGestureFill(app)) << "the paint change is a separate step";
  UndoOnce(window, shell);
  EXPECT_FALSE(TargetHasGestureFill(app));
}

// The same for a pen path started while a paint gesture's end is deferred.
TEST(EditorShellTest, PenPathDuringADeferredPaintGestureIsItsOwnUndoStep) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_TRUE(shell.valid());
  EditorApp& app = EditorShellTestAccess::App(shell);
  ASSERT_NO_FATAL_FAILURE(OpenDeferredPaintGesture(window, shell));

  DriveGlobalShortcut(shell, {ImGuiKey_P});
  for (const Vector2d& point : {Vector2d(60, 20), Vector2d(100, 50)}) {
    ApplyReplayPointer(shell,
                       {.documentPoint = point, .leftMouseDown = true, .leftMousePressed = true});
    ApplyReplayPointer(shell, {.documentPoint = point, .leftMouseReleased = true});
  }
  EXPECT_FALSE(app.undoGestureOpen());
  DriveGlobalShortcut(shell, {ImGuiKey_Enter});
  RunIdleFramesToQuiescence(window, shell, 2);
  ASSERT_THAT(std::string(app.document().document().source()), testing::HasSubstr("<path"));

  UndoOnce(window, shell);
  EXPECT_THAT(std::string(app.document().document().source()),
              testing::Not(testing::HasSubstr("<path")));
  EXPECT_TRUE(TargetHasGestureFill(app)) << "the paint change is a separate step";
  UndoOnce(window, shell);
  EXPECT_FALSE(TargetHasGestureFill(app));
}

/// Render one canvas frame with the pointer at \p documentPoint and the left button \p down.
void ShapeCanvasFrame(gui::EditorWindow& window, EditorShell& shell, const Vector2d& documentPoint,
                      bool down) {
  RenderPaneMouseFrame(window, shell, documentPoint, down, Vector2d(0, 0), Vector2d(640, 480));
}

/// Press the rectangle tool at document (60, 20) and drag it to (100, 50) with live pointer
/// frames.
void BeginLiveRectangleDrag(gui::EditorWindow& window, EditorShell& shell) {
  DriveGlobalShortcut(shell, {ImGuiKey_M});
  ShapeCanvasFrame(window, shell, Vector2d(60, 20), false);
  ShapeCanvasFrame(window, shell, Vector2d(60, 20), true);
  for (const Vector2d& point : {Vector2d(80, 35), Vector2d(100, 50), Vector2d(100, 50)}) {
    ShapeCanvasFrame(window, shell, point, true);
  }
  ASSERT_TRUE(EditorShellTestAccess::ToolDragActive(shell));
}

/// Holds read access to a document on another thread, as the renderer does while it draws, until
/// \ref release, or, when asked, until a writer has been waiting for it.
class DocumentReadHolder {
public:
  /// @param document Document to hold.
  /// @param releaseForAWaitingWriter Let go once a writer has waited 20 ms, and record that.
  DocumentReadHolder(svg::SVGDocument& document, bool releaseForAWaitingWriter)
      : thread_([&document, releaseForAWaitingWriter, this] {
          const svg::DocumentReadAccess access = document.readAccess();
          held_.set_value();
          // The lock prefers writers, so a waiting writer shows as a probe that cannot read. It
          // must keep failing for a while: a non-blocking write attempt sets that state briefly.
          std::optional<std::chrono::steady_clock::time_point> blockedSince;
          while (!releaseRequested_.load()) {
            if (releaseForAWaitingWriter) {
              const bool readable = std::async(std::launch::async, [&document] {
                                      return document.tryReadAccess().has_value();
                                    }).get();
              const auto now = std::chrono::steady_clock::now();
              if (readable) {
                blockedSince.reset();
              } else if (!blockedSince.has_value()) {
                blockedSince = now;
              } else if (now - *blockedSince >= std::chrono::milliseconds(20)) {
                writerWaited_ = true;
                return;
              }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
          }
        }) {
    held_.get_future().wait();
  }
  ~DocumentReadHolder() { release(); }
  DocumentReadHolder(const DocumentReadHolder&) = delete;
  DocumentReadHolder& operator=(const DocumentReadHolder&) = delete;

  /// Let the document go and wait for the thread to end.
  void release() {
    releaseRequested_ = true;
    if (thread_.joinable()) {
      thread_.join();
    }
  }

  /// Whether a writer waited for this holder, which then let go.
  [[nodiscard]] bool writerWaited() const { return writerWaited_.load(); }

private:
  std::promise<void> held_;
  std::atomic<bool> releaseRequested_ = false;
  std::atomic<bool> writerWaited_ = false;
  std::thread thread_;
};

// A shape drag pressed and released while another thread holds the document is buffered whole.
// Its press reaches the tool later, and the tool still gets the drag's end and the modifiers
// held at the release, here Shift for a square.
TEST(EditorShellTest, ShapeDragReleasedBeforeThePressIsDeliveredKeepsItsEnd) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_TRUE(shell.valid());
  EditorApp& app = EditorShellTestAccess::App(shell);
  DriveGlobalShortcut(shell, {ImGuiKey_M});
  ShapeCanvasFrame(window, shell, Vector2d(60, 20), false);

  {
    app.document().document().setThreadingMode(svg::ThreadingMode::ConcurrentDom);
    // A frame that blocked on the held document would wait forever, so the holder lets go for a
    // waiting writer and records it, and the test fails at once instead of at the timeout.
    DocumentReadHolder holder(app.document().document(), /*releaseForAWaitingWriter=*/true);
    ShapeCanvasFrame(window, shell, Vector2d(60, 20), true);
    ShapeCanvasFrame(window, shell, Vector2d(80, 35), true);
    RenderPaneMouseFrame(window, shell, Vector2d(100, 50), /*mouseDown=*/false, Vector2d(0, 0),
                         Vector2d(640, 480), /*shift=*/true);
    EXPECT_FALSE(holder.writerWaited()) << "no frame may block on a document another thread holds";
    ASSERT_FALSE(EditorShellTestAccess::ToolDragActive(shell)) << "the press must stay buffered";
  }
  for (int frame = 0; frame < 3; ++frame) {
    ShapeCanvasFrame(window, shell, Vector2d(100, 50), false);
  }
  RunIdleFramesToQuiescence(window, shell, 2);

  EXPECT_FALSE(EditorShellTestAccess::ToolDragActive(shell));
  EXPECT_THAT(std::string(app.document().document().source()),
              testing::ContainsRegex(R"re(<rect height="40" [^>]*width="40" x="60" )re"))
      << "a 40 by 30 drag with Shift held at the release draws a 40 square";
  EXPECT_THAT(app.undoTimeline().entryCount(), testing::Eq(1u));
}

// Shift let go in the same frame as the button ends the drag without it: the release frame's keys
// and pointer reach the tool before the drag ends.
TEST(EditorShellTest, ShapeDragReleasedWithShiftInOneFrameUsesTheReleaseFrameKeys) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_TRUE(shell.valid());
  EditorApp& app = EditorShellTestAccess::App(shell);
  DriveGlobalShortcut(shell, {ImGuiKey_M});
  ShapeCanvasFrame(window, shell, Vector2d(60, 20), false);
  // Apply each frame's queued key, pointer and button events together, as one host frame does;
  // the frame helper lets go of Shift after each frame.
  ImGuiIO& io = ImGui::GetIO();
  const bool trickle = io.ConfigInputTrickleEventQueue;
  io.ConfigInputTrickleEventQueue = false;
  for (const Vector2d& point : {Vector2d(60, 20), Vector2d(80, 35), Vector2d(100, 50)}) {
    RenderPaneMouseFrame(window, shell, point, /*mouseDown=*/true, Vector2d(0, 0),
                         Vector2d(640, 480), /*shift=*/true);
  }
  ASSERT_TRUE(EditorShellTestAccess::ToolDragActive(shell));

  RenderPaneMouseFrame(window, shell, Vector2d(100, 50), /*mouseDown=*/false, Vector2d(0, 0),
                       Vector2d(640, 480), /*shift=*/false);
  io.ConfigInputTrickleEventQueue = trickle;
  RunIdleFramesToQuiescence(window, shell, 2);

  EXPECT_FALSE(EditorShellTestAccess::ToolDragActive(shell));
  EXPECT_THAT(std::string(app.document().document().source()),
              testing::ContainsRegex(R"re(<rect height="30" [^>]*width="40" x="60" )re"))
      << "the release frame has no Shift, so the drag ends as a 40 by 30 rectangle";
  EXPECT_THAT(app.undoTimeline().entryCount(), testing::Eq(1u));
}

// A replayed release delivers its own modifiers too.
TEST(EditorShellTest, ReplayedShapeReleaseUsesTheReleaseFrameModifiers) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_TRUE(shell.valid());
  EditorApp& app = EditorShellTestAccess::App(shell);
  DriveGlobalShortcut(shell, {ImGuiKey_M});
  const MouseModifiers shift{.shift = true};
  ApplyReplayPointer(shell, {.documentPoint = Vector2d(60, 20),
                             .leftMouseDown = true,
                             .leftMousePressed = true,
                             .modifiers = shift});
  ApplyReplayPointer(
      shell, {.documentPoint = Vector2d(100, 50), .leftMouseDown = true, .modifiers = shift});
  (void)app.flushFrame();
  ASSERT_THAT(std::string(app.document().document().source()),
              testing::ContainsRegex(R"re(<rect height="40" [^>]*width="40" x="60" )re"))
      << "Shift held during the drag draws a square";

  ApplyReplayPointer(shell, {.documentPoint = Vector2d(100, 50), .leftMouseReleased = true});
  RunIdleFramesToQuiescence(window, shell, 2);

  EXPECT_THAT(std::string(app.document().document().source()),
              testing::ContainsRegex(R"re(<rect height="30" [^>]*width="40" x="60" )re"))
      << "the release frame has no Shift, so the drag ends as a 40 by 30 rectangle";
  EXPECT_THAT(app.undoTimeline().entryCount(), testing::Eq(1u));
}

// A frame that finds the button up ends the drag even when no release event arrived, so the
// shape keeps its undo step and the tool is not left dragging.
TEST(EditorShellTest, ShapeDragEndsWhenTheButtonReleaseIsMissed) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_TRUE(shell.valid());
  EditorApp& app = EditorShellTestAccess::App(shell);

  BeginLiveRectangleDrag(window, shell);
  // Drop the held button without a release event, as when the window misses the button-up.
  ImGui::GetIO().ClearInputMouse();
  ShapeCanvasFrame(window, shell, Vector2d(100, 50), false);
  ShapeCanvasFrame(window, shell, Vector2d(100, 50), false);
  app.flushFrame();

  EXPECT_FALSE(EditorShellTestAccess::ToolDragActive(shell));
  EXPECT_EQ(app.undoTimeline().entryCount(), 1u);
}

// Returning from a file dialog mid-drag finishes the shape rather than leaving the tool dragging.
TEST(EditorShellTest, FileDialogInputResetFinishesAShapeDrag) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_TRUE(shell.valid());
  EditorApp& app = EditorShellTestAccess::App(shell);

  BeginReplayedRectangleDrag(shell);
  EditorShellTestAccess::ResetFileDialogInput(shell);
  app.flushFrame();

  EXPECT_FALSE(EditorShellTestAccess::ToolDragActive(shell));
  EXPECT_EQ(app.undoTimeline().entryCount(), 1u);
}

// A drag frame whose pointer and keys did not change asks for no new frame.
TEST(EditorShellTest, UnchangedShapeDragFrameRequestsNoRender) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_TRUE(shell.valid());

  BeginReplayedRectangleDrag(shell);
  EditorShellTestAccess::ClearRequestRenderAtEndOfFrame(shell);
  shell.queueDocumentSpaceReplayInputForTesting(
      {.documentPoint = Vector2d(100, 50), .leftMouseDown = true});
  EditorShellTestAccess::ApplyPendingDocumentSpaceReplayInput(shell);

  EXPECT_FALSE(EditorShellTestAccess::RequestRenderAtEndOfFrame(shell));
}

// A shape or pen press where no container accepts new artwork flashes the refusing container, as
// other refused edits do.
TEST(EditorShellTest, DrawingToolPressWithNoInsertionTargetFlashesTheLock) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }
  for (const ImGuiKey toolKey : {ImGuiKey_M, ImGuiKey_P}) {
    SCOPED_TRACE(ImGui::GetKeyName(toolKey));
    EditorShell shell(window, OptionsWithSource(R"svg(
<svg xmlns="http://www.w3.org/2000/svg" width="120" height="80" data-donner-locked="true">
  <rect id="background" width="120" height="80" fill="#ffffff"/>
</svg>)svg"));
    ASSERT_TRUE(shell.valid());
    EditorApp& app = EditorShellTestAccess::App(shell);
    const std::string before(app.document().document().source());

    DriveGlobalShortcut(shell, {toolKey});
    ApplyReplayPointer(
        shell,
        {.documentPoint = Vector2d(60, 20), .leftMouseDown = true, .leftMousePressed = true});
    ApplyReplayPointer(shell, {.documentPoint = Vector2d(60, 20), .leftMouseReleased = true});

    const std::optional<svg::SVGElement> flashed =
        EditorShellTestAccess::LockedRejectionFlashElement(shell);
    EXPECT_THAT(flashed, testing::Optional(app.document().document().svgElement()));
    EXPECT_EQ(std::string(app.document().document().source()), before);
  }
}

TEST(EditorShellTest, XrayClickPicksFrontAndHoldCanPickThroughAGroup) {
  gui::EditorWindow window(TestWindowOptions({
      .title = "X-ray Selection",
      .initialWidth = 1050,
      .initialHeight = 740,
      .forceOffscreenRenderTarget = true,
      .enableFramebufferReadback = true,
  }));
  ASSERT_TRUE(window.valid());
  EditorShell shell(
      window,
      OptionsWithSource(
          R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="300" height="220" viewBox="0 0 300 220">
    <g><g><rect id="base" x="30" y="40" width="190" height="150" rx="12" fill="#455372"/>
    <circle id="disc" cx="175" cy="100" r="65" fill="#a26954"/></g></g></svg>)svg"));
  for (int i = 0; i < 5; ++i) {
    RunFrameWithMouse(window, shell, ImVec2(-10, -10), false);
    ASSERT_TRUE(tests::WaitForNoRenderInFlight(shell.renderWorkerForReplay()));
  }
  ImGui::GetIO().AddKeyEvent(ImGuiKey_A, true);
  RunFrameWithMouse(window, shell, ImVec2(-10, -10), false);
  ImGui::GetIO().AddKeyEvent(ImGuiKey_A, false);
  const auto at = [&](double x, double y) {
    const auto p = shell.viewportForReadback().documentToScreen(Vector2d(x, y));
    return ImVec2(p.x, p.y);
  };
  const ImVec2 overlap = at(155, 110);
  RunFrameWithMouse(window, shell, overlap, false);
  ASSERT_TRUE(EditorShellTestAccess::ActiveToolIsDirectSelect(shell));
  WriteEditorScreenshot(CaptureFrameWithMouse(window, shell, overlap), "xray-hover.png");
  ASSERT_EQ(EditorShellTestAccess::XrayCandidateCount(shell), 2u) << overlap.x << "," << overlap.y;
  EXPECT_TRUE(EditorShellTestAccess::XrayMatchesIdentityOffset(shell, 0, 0));
  EXPECT_FALSE(EditorShellTestAccess::XrayMatchesIdentityOffset(shell, 0, 1));
  EXPECT_FALSE(EditorShellTestAccess::XrayMatchesIdentityOffset(shell, 1, 0));
  ClickAt(window, shell, overlap);
  EXPECT_EQ(shell.selectedElementLabelForReadback(), "<circle> #disc");
  const ImVec2 hold = at(178, 117);
  RunFrameWithMouse(window, shell, hold, true);
  // INVARIANT: Advance through the press deadline on the test clock without a host timing
  // dependency.
  ImGui::GetIO().MouseDownDuration[0] = 0.36f;
  const ImVec2 holdJitter(hold.x + 1.0f, hold.y);
  RunFrameWithMouse(window, shell, holdJitter, true);
  RunFrameWithMouse(window, shell, holdJitter, false);
  const auto first = CurrentPopupFirstButtonCenter();
  ASSERT_TRUE(first.has_value());
  const ImVec2 backRow(first->x, first->y + ImGui::GetTextLineHeightWithSpacing() +
                                     ImGui::GetFrameHeightWithSpacing() +
                                     ImGui::GetStyle().ItemSpacing.y);
  WriteEditorScreenshot(CaptureFrameWithMouse(window, shell, backRow), "xray-picker.png");
  ClickAt(window, shell, backRow);
  EXPECT_EQ(shell.selectedElementLabelForReadback(), "<rect> #base");
  EXPECT_FALSE(CurrentPopupFirstButtonCenter().has_value());

  ImGui::GetIO().AddKeyEvent(ImGuiMod_Shift, true);
  ClickAt(window, shell, overlap);
  ImGui::GetIO().AddKeyEvent(ImGuiMod_Shift, false);
  RunFrameWithMouse(window, shell, overlap, false);
  EXPECT_EQ(EditorShellTestAccess::App(shell).selectedElements().size(), 2u);
}

TEST(EditorShellTest, ToolbarEyedropperButtonArmsWithoutSamplingItsActivationClick) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "Hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_THAT(shell.valid(), testing::Eq(true));
  const ImVec2 paneOrigin(0.0f, 0.0f);
  const ImVec2 contentRegion(640.0f, 480.0f);
  const ImVec2 eyedropperCenter =
      ToolbarSlotCenter(shell, paneOrigin, contentRegion, ToolbarSlot::Eyedropper);
  RenderToolPaletteFrame(window, shell, paneOrigin, contentRegion, eyedropperCenter,
                         /*mouseDown=*/false);
  RenderToolPaletteFrame(window, shell, paneOrigin, contentRegion, eyedropperCenter,
                         /*mouseDown=*/true);
  EXPECT_THAT(EditorShellTestAccess::ActiveToolIsEyedropper(shell), testing::Eq(false));
  RenderToolPaletteFrame(window, shell, paneOrigin, contentRegion, eyedropperCenter,
                         /*mouseDown=*/false);
  EXPECT_THAT(EditorShellTestAccess::ActiveToolIsEyedropper(shell), testing::Eq(true));
}

TEST(EditorShellTest, StrokeColorPopupEyedropperButtonTargetsStroke) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "Hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_THAT(shell.valid(), testing::Eq(true));
  constexpr ImVec2 kWidgetCursor(20.0f, 40.0f);
  constexpr ImVec2 kStrokeSwatch(57.0f, 76.0f);
  ClickToolbar(window, shell, kWidgetCursor, kStrokeSwatch);
  EXPECT_THAT(EditorShellTestAccess::ActivePaintTargetIsStroke(shell), testing::Eq(true));
  ClickToolbar(window, shell, kWidgetCursor, kStrokeSwatch);
  // INVARIANT: The pointer must land below the paint type row to activate the eyedropper.
  const std::optional<ImVec2> popupButton = CurrentPopupFirstButtonCenter();
  ASSERT_THAT(popupButton, testing::Optional(testing::_));
  const ImVec2 pickButton(popupButton->x, popupButton->y + internal::kPaintTypeButtonSize +
                                              ImGui::GetStyle().ItemSpacing.y);
  RenderToolbarFrame(window, shell, kWidgetCursor, pickButton, /*mouseDown=*/false);
  RenderToolbarFrame(window, shell, kWidgetCursor, pickButton, /*mouseDown=*/true);
  EXPECT_THAT(EditorShellTestAccess::ActiveToolIsEyedropper(shell), testing::Eq(false));
  RenderToolbarFrame(window, shell, kWidgetCursor, pickButton, /*mouseDown=*/false);
  EXPECT_THAT(EditorShellTestAccess::ActiveToolIsEyedropper(shell), testing::Eq(true));
  EXPECT_THAT(EditorShellTestAccess::EyedropperTargetsStroke(shell), testing::Eq(true));
}

TEST(EditorShellTest, ActivePaintSwatchRoutesToolbarAndShortcutWithoutChangingSource) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "Hidden editor window is unavailable on this host";
  }
  constexpr std::string_view kSource =
      R"(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64">
<rect id="target" x="4" y="4" width="40" height="40" fill="red" stroke="blue"/>
</svg>)";
  EditorShell shell(window, OptionsWithSource(kSource));
  ASSERT_THAT(shell.valid(), testing::Eq(true));
  EditorApp& app = EditorShellTestAccess::App(shell);
  const auto target = app.document().document().querySelector("#target");
  ASSERT_THAT(target, testing::Optional(testing::_));
  app.setSelection(*target);
  const std::string sourceBefore(app.document().document().source());
  constexpr ImVec2 kWidgetCursor(20.0f, 40.0f);
  constexpr ImVec2 kStrokeOnly(57.0f, 76.0f);
  constexpr ImVec2 kFillOnly(28.0f, 48.0f);

  EXPECT_THAT(EditorShellTestAccess::ActivePaintTargetIsStroke(shell), testing::Eq(false));
  ClickToolbar(window, shell, kWidgetCursor, kStrokeOnly);
  EXPECT_THAT(EditorShellTestAccess::ActivePaintTargetIsStroke(shell), testing::Eq(true));
  EXPECT_THAT(CurrentPopupFirstButtonCenter(), testing::Eq(std::nullopt));
  EXPECT_THAT(std::string(app.document().document().source()), testing::Eq(sourceBefore));
  EXPECT_THAT(app.canUndo(), testing::Eq(false));

  const ImVec2 paneOrigin(0.0f, 0.0f);
  const ImVec2 contentRegion(640.0f, 480.0f);
  const ImVec2 eyedropperCenter =
      ToolbarSlotCenter(shell, paneOrigin, contentRegion, ToolbarSlot::Eyedropper);
  RenderToolPaletteFrame(window, shell, paneOrigin, contentRegion, eyedropperCenter, false);
  RenderToolPaletteFrame(window, shell, paneOrigin, contentRegion, eyedropperCenter, true);
  RenderToolPaletteFrame(window, shell, paneOrigin, contentRegion, eyedropperCenter, false);
  EXPECT_THAT(EditorShellTestAccess::ActiveToolIsEyedropper(shell), testing::Eq(true));
  EXPECT_THAT(EditorShellTestAccess::EyedropperTargetsStroke(shell), testing::Eq(true));

  ClickToolbar(window, shell, kWidgetCursor, kFillOnly);
  EXPECT_THAT(EditorShellTestAccess::ActivePaintTargetIsStroke(shell), testing::Eq(false));
  EXPECT_THAT(EditorShellTestAccess::ActiveToolIsEyedropper(shell), testing::Eq(false));
  EXPECT_THAT(EditorShellTestAccess::EyedropperCaptureEnabled(shell), testing::Eq(false));
  EXPECT_THAT(std::string(app.document().document().source()), testing::Eq(sourceBefore));
  EXPECT_THAT(app.canUndo(), testing::Eq(false));

  DriveGlobalShortcut(shell, {ImGuiKey_I});
  EXPECT_THAT(EditorShellTestAccess::ActiveToolIsEyedropper(shell), testing::Eq(true));
  EXPECT_THAT(EditorShellTestAccess::EyedropperTargetsStroke(shell), testing::Eq(false));
  DriveGlobalShortcut(shell, {ImGuiKey_Escape});
  EXPECT_THAT(EditorShellTestAccess::ActivePaintTargetIsStroke(shell), testing::Eq(false));
}

TEST(EditorShellTest, SingleNoneControlClearsActiveSelectedStrokeWithOneUndo) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "Hidden editor window is unavailable on this host";
  }
  constexpr std::string_view kSource =
      R"(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64">
<rect id="first" x="4" y="4" width="20" height="20" fill="red" stroke="blue"/>
<rect id="second" x="30" y="4" width="20" height="20" fill="green" stroke="black"/>
</svg>)";
  EditorShell shell(window, OptionsWithSource(kSource));
  ASSERT_THAT(shell.valid(), testing::Eq(true));
  EditorApp& app = EditorShellTestAccess::App(shell);
  svg::SVGDocument& document = app.document().document();
  const auto first = document.querySelector("#first");
  const auto second = document.querySelector("#second");
  ASSERT_THAT(first, testing::Optional(testing::_));
  ASSERT_THAT(second, testing::Optional(testing::_));
  app.setSelection(std::vector<svg::SVGElement>{*first, *second});
  const std::string before(document.source());
  const std::string fillBefore = app.activePaintStyle().fill;
  constexpr ImVec2 kWidgetCursor(20.0f, 40.0f);
  ClickToolbar(window, shell, kWidgetCursor, ImVec2(57.0f, 76.0f));
  ASSERT_THAT(EditorShellTestAccess::ActivePaintTargetIsStroke(shell), testing::Eq(true));
  ClickToolbar(window, shell, kWidgetCursor, ImVec2(76.0f, 73.0f));
  EXPECT_THAT(app.activePaintStyle().stroke, testing::Eq("none"));
  EXPECT_THAT(app.activePaintStyle().fill, testing::Eq(fillBefore));
  EXPECT_THAT(app.selectedElements(), testing::SizeIs(2));
  EXPECT_THAT(std::string(document.source()), testing::Ne(before));
  EXPECT_THAT(std::string(*first->getAttribute("style")), testing::HasSubstr("stroke: none"));
  EXPECT_THAT(std::string(*second->getAttribute("style")), testing::HasSubstr("stroke: none"));
  ASSERT_THAT(app.undoTimeline().nextUndoLabel(),
              testing::Optional(testing::Eq("Set stroke to none")));
  app.undo();
  app.flushFrame();
  EXPECT_THAT(std::string(document.source()), testing::Eq(before));
  ASSERT_THAT(app.selectedElements(), testing::SizeIs(2));
  EXPECT_THAT(std::string(app.selectedElements()[0].id()), testing::Eq("first"));
  EXPECT_THAT(std::string(app.selectedElements()[1].id()), testing::Eq("second"));
  app.redo();
  app.flushFrame();
  EXPECT_THAT(std::string(document.source()), testing::Ne(before));
  EXPECT_THAT(EditorShellTestAccess::ActivePaintTargetIsStroke(shell), testing::Eq(true));
}

/// A point \p offset into the saturation and value square of the solid color picker of the open
/// paint popup, below the paint type row and the Pick from document button.
std::optional<ImVec2> SolidPaintPickerPoint(const ImVec2& offset) {
  ImGuiContext* context = ImGui::GetCurrentContext();
  if (context == nullptr || context->OpenPopupStack.empty() ||
      context->OpenPopupStack.back().Window == nullptr) {
    return std::nullopt;
  }
  const ImGuiWindow* popup = context->OpenPopupStack.back().Window;
  const float rowsAbove = internal::kPaintTypeButtonSize + ImGui::GetStyle().ItemSpacing.y +
                          ImGui::GetFrameHeightWithSpacing();
  return ImVec2(popup->DC.CursorStartPos.x + offset.x,
                popup->DC.CursorStartPos.y + rowsAbove + offset.y);
}

TEST(EditorShellTest, SolidColorPickerDragIsOneUndoStep) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "Hidden editor window is unavailable on this host";
  }
  constexpr std::string_view kSource =
      R"(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64">
<rect id="target" x="4" y="4" width="40" height="40" fill="red"/>
</svg>)";
  EditorShell shell(window, OptionsWithSource(kSource));
  ASSERT_THAT(shell.valid(), testing::Eq(true));
  EditorApp& app = EditorShellTestAccess::App(shell);
  svg::SVGDocument& document = app.document().document();
  const auto target = document.querySelector("#target");
  ASSERT_THAT(target, testing::Optional(testing::_));
  app.setSelection(*target);
  const std::string before(document.source());
  constexpr ImVec2 kWidgetCursor(20.0f, 40.0f);
  constexpr ImVec2 kFillSwatch(28.0f, 48.0f);
  ClickToolbar(window, shell, kWidgetCursor, kFillSwatch);
  RenderToolbarFrame(window, shell, kWidgetCursor, kFillSwatch, /*mouseDown=*/false);

  const std::optional<ImVec2> start = SolidPaintPickerPoint(ImVec2(30.0f, 30.0f));
  ASSERT_THAT(start, testing::Ne(std::nullopt));
  RenderToolbarFrame(window, shell, kWidgetCursor, *start, /*mouseDown=*/false);
  RenderToolbarFrame(window, shell, kWidgetCursor, *start, /*mouseDown=*/true);
  for (int step = 1; step <= 4; ++step) {
    const ImVec2 point(start->x + 8.0f * step, start->y + 6.0f * step);
    RenderToolbarFrame(window, shell, kWidgetCursor, point, /*mouseDown=*/true);
  }
  EXPECT_THAT(app.undoTimeline().entryCount(), testing::Eq(0u));
  const ImVec2 end(start->x + 32.0f, start->y + 24.0f);
  RenderToolbarFrame(window, shell, kWidgetCursor, end, /*mouseDown=*/false);
  RenderToolbarFrame(window, shell, kWidgetCursor, end, /*mouseDown=*/false);

  EXPECT_THAT(std::string(document.source()), testing::Ne(before));
  EXPECT_THAT(app.undoTimeline().entryCount(), testing::Eq(1u));
  EXPECT_THAT(app.undoTimeline().nextUndoLabel(),
              testing::Optional(testing::Eq("Change fill color")));
  app.undo();
  app.flushFrame();
  EXPECT_THAT(std::string(document.source()), testing::Eq(before));
}

/// Center of paint type button @p index (None, Solid, Linear, Radial) in the open paint popup.
std::optional<ImVec2> PaintTypeButtonCenter(int index) {
  ImGuiContext* context = ImGui::GetCurrentContext();
  if (context == nullptr || context->OpenPopupStack.empty() ||
      context->OpenPopupStack.back().Window == nullptr) {
    return std::nullopt;
  }
  const ImGuiWindow* popup = context->OpenPopupStack.back().Window;
  const float step = internal::kPaintTypeButtonSize + ImGui::GetStyle().ItemSpacing.x;
  return ImVec2(popup->DC.CursorStartPos.x + step * static_cast<float>(index) +
                    internal::kPaintTypeButtonSize * 0.5f,
                popup->DC.CursorStartPos.y + internal::kPaintTypeButtonSize * 0.5f);
}

/// A point on the gradient ramp at @p offset, or in the stop marker band below it.
ImVec2 RampPoint(const EditorShell& shell, double offset, bool markerBand) {
  const Box2d ramp = EditorShellTestAccess::PaintRampRect(shell);
  const double y = markerBand ? ramp.bottomRight.y - internal::kGradientStopBandHeight * 0.5
                              : ramp.topLeft.y + internal::kGradientRampHeight * 0.5;
  return ImVec2(static_cast<float>(ramp.topLeft.x + offset * internal::kGradientRampWidth),
                static_cast<float>(y));
}

/// Press at @p from, move through @p steps frames to @p to, and release there.
void DragInToolbarPopup(gui::EditorWindow& window, EditorShell& shell, const ImVec2& cursor,
                        const ImVec2& from, const ImVec2& to, int steps = 4) {
  RenderToolbarFrame(window, shell, cursor, from, /*mouseDown=*/false);
  RenderToolbarFrame(window, shell, cursor, from, /*mouseDown=*/true);
  for (int step = 1; step <= steps; ++step) {
    const float t = static_cast<float>(step) / static_cast<float>(steps);
    RenderToolbarFrame(window, shell, cursor,
                       ImVec2(from.x + (to.x - from.x) * t, from.y + (to.y - from.y) * t),
                       /*mouseDown=*/true);
  }
  RenderToolbarFrame(window, shell, cursor, to, /*mouseDown=*/false);
  RenderToolbarFrame(window, shell, cursor, to, /*mouseDown=*/false);
}

std::vector<double> PopupStopOffsets(const EditorShell& shell) {
  std::vector<double> offsets;
  const auto& gradient = EditorShellTestAccess::PaintPopup(shell).gradient();
  if (gradient.has_value()) {
    for (const GradientStopDescription& stop : gradient->stops) {
      offsets.push_back(stop.offset);
    }
  }
  return offsets;
}

TEST(EditorShellTest, PaintPopupEditsAGradientWithOneUndoStepPerGesture) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "Hidden editor window is unavailable on this host";
  }
  constexpr std::string_view kSource =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64">
<rect id="target" x="4" y="4" width="40" height="40" fill="red"/>
</svg>)svg";
  EditorShell shell(window, OptionsWithSource(kSource));
  ASSERT_THAT(shell.valid(), testing::Eq(true));
  EditorApp& app = EditorShellTestAccess::App(shell);
  svg::SVGDocument& document = app.document().document();
  const auto target = document.querySelector("#target");
  ASSERT_THAT(target, testing::Optional(testing::_));
  app.setSelection(*target);
  const std::string before(document.source());
  constexpr ImVec2 kWidgetCursor(20.0f, 40.0f);
  constexpr ImVec2 kFillSwatch(28.0f, 48.0f);
  ClickToolbar(window, shell, kWidgetCursor, kFillSwatch);
  RenderToolbarFrame(window, shell, kWidgetCursor, kFillSwatch, /*mouseDown=*/false);
  const auto undoCount = [&] { return app.undoTimeline().entryCount(); };

  const std::optional<ImVec2> linear = PaintTypeButtonCenter(2);
  ASSERT_THAT(linear, testing::Ne(std::nullopt));
  ClickToolbar(window, shell, kWidgetCursor, *linear);
  EXPECT_THAT(undoCount(), testing::Eq(1u));
  EXPECT_THAT(std::string(*target->getAttribute("style")),
              testing::HasSubstr("fill: url(#target-fill)"));
  EXPECT_THAT(EditorShellTestAccess::PaintPopup(shell).kind(),
              testing::Eq(PaintKind::LinearGradient));
  RenderToolbarFrame(window, shell, kWidgetCursor, kFillSwatch, /*mouseDown=*/false);

  ClickToolbar(window, shell, kWidgetCursor, RampPoint(shell, 0.5, /*markerBand=*/false));
  EXPECT_THAT(undoCount(), testing::Eq(2u));
  EXPECT_THAT(PopupStopOffsets(shell),
              testing::Pointwise(testing::DoubleNear(0.01), {0.0, 0.5, 1.0}));
  EXPECT_THAT(EditorShellTestAccess::PaintPopup(shell).selectedStop(), testing::Optional(1u));

  DragInToolbarPopup(window, shell, kWidgetCursor, RampPoint(shell, 0.5, /*markerBand=*/true),
                     RampPoint(shell, 0.75, /*markerBand=*/true));
  EXPECT_THAT(undoCount(), testing::Eq(3u));
  EXPECT_THAT(PopupStopOffsets(shell),
              testing::Pointwise(testing::DoubleNear(0.01), {0.0, 0.75, 1.0}));
  EXPECT_THAT(app.undoTimeline().nextUndoLabel(),
              testing::Optional(testing::Eq(kMoveGradientStopLabel)));

  const ImVec2 grab = RampPoint(shell, 0.75, /*markerBand=*/true);
  DragInToolbarPopup(window, shell, kWidgetCursor, grab, ImVec2(grab.x, grab.y + 60.0f));
  EXPECT_THAT(undoCount(), testing::Eq(4u));
  EXPECT_THAT(PopupStopOffsets(shell), testing::Pointwise(testing::DoubleNear(0.01), {0.0, 1.0}));

  const std::optional<ImVec2> solid = PaintTypeButtonCenter(1);
  ASSERT_THAT(solid, testing::Ne(std::nullopt));
  ClickToolbar(window, shell, kWidgetCursor, *solid);
  EXPECT_THAT(undoCount(), testing::Eq(5u));
  EXPECT_THAT(EditorShellTestAccess::PaintPopup(shell).kind(), testing::Eq(PaintKind::Solid));
  EXPECT_THAT(std::string(document.source()), testing::Not(testing::HasSubstr("Gradient")));

  for (int step = 0; step < 5; ++step) {
    app.undo();
    app.flushFrame();
  }
  EXPECT_THAT(std::string(document.source()), testing::Eq(before));
}

TEST(EditorShellTest, PaintPopupMixedSelectionAppliesTheChosenTypeToAll) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "Hidden editor window is unavailable on this host";
  }
  constexpr std::string_view kSource =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64">
<defs><linearGradient id="g"><stop offset="0" stop-color="red"/><stop offset="1" stop-color="blue"/></linearGradient></defs>
<rect id="a" x="4" y="4" width="20" height="20" fill="url(#g)"/>
<rect id="b" x="30" y="4" width="20" height="20" fill="blue"/>
</svg>)svg";
  EditorShell shell(window, OptionsWithSource(kSource));
  ASSERT_THAT(shell.valid(), testing::Eq(true));
  EditorApp& app = EditorShellTestAccess::App(shell);
  svg::SVGDocument& document = app.document().document();
  app.setSelection(
      std::vector<svg::SVGElement>{*document.querySelector("#a"), *document.querySelector("#b")});
  constexpr ImVec2 kWidgetCursor(20.0f, 40.0f);
  constexpr ImVec2 kFillSwatch(28.0f, 48.0f);
  ClickToolbar(window, shell, kWidgetCursor, kFillSwatch);
  RenderToolbarFrame(window, shell, kWidgetCursor, kFillSwatch, /*mouseDown=*/false);
  EXPECT_THAT(EditorShellTestAccess::PaintPopup(shell).kind(), testing::Eq(PaintKind::Mixed));

  const std::optional<ImVec2> radial = PaintTypeButtonCenter(3);
  ASSERT_THAT(radial, testing::Ne(std::nullopt));
  ClickToolbar(window, shell, kWidgetCursor, *radial);
  EXPECT_THAT(app.undoTimeline().entryCount(), testing::Eq(1u));
  EXPECT_THAT(EditorShellTestAccess::PaintPopup(shell).kind(),
              testing::Eq(PaintKind::RadialGradient));
  EXPECT_THAT(std::string(*document.querySelector("#a")->getAttribute("style")),
              testing::HasSubstr("fill: url(#a-fill)"));
  EXPECT_THAT(std::string(*document.querySelector("#b")->getAttribute("style")),
              testing::HasSubstr("fill: url(#b-fill)"));
}

TEST(EditorShellTest, PaintKeysSwitchSwapDefaultAndClearPaint) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "Hidden editor window is unavailable on this host";
  }
  constexpr std::string_view kSource =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64">
<defs><linearGradient id="g"><stop offset="0" stop-color="red"/><stop offset="1" stop-color="blue"/></linearGradient></defs>
<rect id="target" x="4" y="4" width="40" height="40" fill="url(#g)" stroke="green"/>
</svg>)svg";
  EditorShell shell(window, OptionsWithSource(kSource));
  ASSERT_THAT(shell.valid(), testing::Eq(true));
  EditorApp& app = EditorShellTestAccess::App(shell);
  svg::SVGDocument& document = app.document().document();
  const auto target = document.querySelector("#target");
  ASSERT_THAT(target, testing::Optional(testing::_));
  app.setSelection(*target);
  const std::string before(document.source());

  DriveGlobalShortcut(shell, {ImGuiKey_X});
  EXPECT_THAT(EditorShellTestAccess::ActivePaintTargetIsStroke(shell), testing::Eq(true));
  DriveGlobalShortcut(shell, {ImGuiKey_X});
  EXPECT_THAT(EditorShellTestAccess::ActivePaintTargetIsStroke(shell), testing::Eq(false));
  EXPECT_THAT(app.canUndo(), testing::Eq(false));

  DriveGlobalShortcut(shell, {ImGuiKey_Slash});
  EXPECT_THAT(app.undoTimeline().nextUndoLabel(),
              testing::Optional(testing::Eq("Set fill to none")));
  EXPECT_THAT(std::string(*target->getAttribute("style")), testing::HasSubstr("fill: none"));
  EXPECT_THAT(document.querySelector("#g"), testing::Eq(std::nullopt));
  EXPECT_THAT(app.activePaintStyle().fill, testing::Eq("none"));

  DriveGlobalShortcut(shell, {ImGuiKey_X}, /*ctrl=*/false, /*shift=*/true);
  EXPECT_THAT(app.undoTimeline().nextUndoLabel(),
              testing::Optional(testing::Eq("Swap fill and stroke")));
  EXPECT_THAT(std::string(*target->getAttribute("style")), testing::HasSubstr("stroke: none"));

  DriveGlobalShortcut(shell, {ImGuiKey_D});
  EXPECT_THAT(app.undoTimeline().nextUndoLabel(),
              testing::Optional(testing::Eq("Default fill and stroke")));
  EXPECT_THAT(std::string(*target->getAttribute("style")), testing::HasSubstr("fill: #ffffff"));
  EXPECT_THAT(std::string(*target->getAttribute("style")), testing::HasSubstr("stroke: #000000"));
  EXPECT_THAT(app.activePaintStyle().fill, testing::Eq("#ffffff"));
  EXPECT_THAT(app.activePaintStyle().stroke, testing::Eq("#000000"));
  EXPECT_THAT(app.undoTimeline().entryCount(), testing::Eq(3u));

  for (int step = 0; step < 3; ++step) {
    app.undo();
    app.flushFrame();
  }
  EXPECT_THAT(std::string(document.source()), testing::Eq(before));
}

bool DrawDataContainsTexture(ImTextureID texture) {
  const ImDrawData* drawData = ImGui::GetDrawData();
  if (drawData == nullptr) {
    return false;
  }
  for (int listIndex = 0; listIndex < drawData->CmdListsCount; ++listIndex) {
    for (const ImDrawCmd& command : drawData->CmdLists[listIndex]->CmdBuffer) {
      if (command.GetTexID() == texture) {
        return true;
      }
    }
  }
  return false;
}

/// A rectangle filled with a two-stop gradient, alone in the document.
constexpr std::string_view kGradientTargetSvg =
    R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64">
<defs><linearGradient id="g"><stop offset="0" stop-color="red"/><stop offset="0.5" stop-color="green"/><stop offset="1" stop-color="blue"/></linearGradient></defs>
<rect id="target" x="4" y="4" width="40" height="40" fill="url(#g)"/>
</svg>)svg";

/// A rectangle filled with a gradient that has no stop markers.
constexpr std::string_view kEmptyGradientTargetSvg =
    R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64">
<defs><linearGradient id="g"/></defs>
<rect id="target" x="4" y="4" width="40" height="40" fill="url(#g)"/>
</svg>)svg";

constexpr ImVec2 kPaintWidgetCursor(20.0f, 40.0f);
constexpr ImVec2 kPaintFillSwatch(28.0f, 48.0f);

/// Select #target and open the fill popup on it.
void OpenFillPopupOnTarget(gui::EditorWindow& window, EditorShell& shell) {
  EditorApp& app = EditorShellTestAccess::App(shell);
  const auto target = app.document().document().querySelector("#target");
  ASSERT_THAT(target, testing::Optional(testing::_));
  app.setSelection(*target);
  ClickToolbar(window, shell, kPaintWidgetCursor, kPaintFillSwatch);
  RenderToolbarFrame(window, shell, kPaintWidgetCursor, kPaintFillSwatch, /*mouseDown=*/false);
}

/// End a render started by `EditorShellTestAccess::BeginHeldRender` and drop its result.
void ReleaseHeldRender(RenderWorker& renderer) {
  renderer.setReplayDocumentAccessBlockedForTesting(false);
  renderer.cancelInFlight();
  EXPECT_TRUE(tests::WaitForNoRenderInFlight(renderer));
  std::ignore = renderer.pollResult();
}

/// Open the fill popup on #target and hold a render, so popup edits wait for the renderer.
RenderWorker& OpenFillPopupBehindAHeldRender(gui::EditorWindow& window, EditorShell& shell) {
  EditorShellTestAccess::ConfigureViewport(shell, Box2d::FromXYWH(0.0, 0.0, 120.0, 80.0));
  OpenFillPopupOnTarget(window, shell);
  RenderWorker& renderer = EditorShellTestAccess::BeginHeldRender(shell);
  EXPECT_TRUE(renderer.isBusy());
  // INVARIANT: The popup must observe a busy frame before the next edit can be deferred.
  RenderToolbarFrame(window, shell, kPaintWidgetCursor, kPaintFillSwatch, /*mouseDown=*/false);
  return renderer;
}

TEST(EditorShellTest, PaintPopupDefersEditsWhileTheRendererOwnsTheDocument) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "Hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kGradientTargetSvg));
  ASSERT_THAT(shell.valid(), testing::Eq(true));
  EditorApp& app = EditorShellTestAccess::App(shell);
  RenderWorker& renderer = OpenFillPopupBehindAHeldRender(window, shell);
  const std::string before(app.document().document().source());
  const std::optional<ImVec2> radial = PaintTypeButtonCenter(3);
  ASSERT_THAT(radial, testing::Ne(std::nullopt));

  ClickToolbar(window, shell, kPaintWidgetCursor, *radial);
  ASSERT_TRUE(renderer.isBusy()) << "the click must land while the renderer owns the document";
  EXPECT_THAT(std::string(app.document().document().source()), testing::Eq(before));
  EXPECT_THAT(EditorShellTestAccess::PaintPopup(shell).kind(),
              testing::Eq(PaintKind::LinearGradient));

  ReleaseHeldRender(renderer);
  RenderToolbarFrame(window, shell, kPaintWidgetCursor, kPaintFillSwatch, /*mouseDown=*/false);
  EXPECT_THAT(EditorShellTestAccess::PaintPopup(shell).kind(),
              testing::Eq(PaintKind::RadialGradient));
  EXPECT_THAT(app.undoTimeline().entryCount(), testing::Eq(1u));
}

TEST(EditorShellTest, PaintPopupEmptyRampAddAndMoveDoesNotReportAChangedPaint) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "Hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kEmptyGradientTargetSvg));
  ASSERT_THAT(shell.valid(), testing::Eq(true));
  EditorApp& app = EditorShellTestAccess::App(shell);
  EditorShellTestAccess::ConfigureViewport(shell, Box2d::FromXYWH(0.0, 0.0, 120.0, 80.0));
  OpenFillPopupOnTarget(window, shell);

  const ImVec2 press = RampPoint(shell, 0.25, /*markerBand=*/false);
  const ImVec2 move = RampPoint(shell, 0.75, /*markerBand=*/false);
  RenderToolbarFrame(window, shell, kPaintWidgetCursor, press, /*mouseDown=*/false);
  RenderToolbarFrame(window, shell, kPaintWidgetCursor, press, /*mouseDown=*/true);
  RenderToolbarFrame(window, shell, kPaintWidgetCursor, move, /*mouseDown=*/true);
  RenderToolbarFrame(window, shell, kPaintWidgetCursor, move, /*mouseDown=*/false);
  app.flushFrame();

  EXPECT_THAT(PopupStopOffsets(shell), testing::Pointwise(testing::DoubleNear(1e-6), {0.25}));
  EXPECT_THAT(app.undoTimeline().entryCount(), testing::Eq(1u));
  EXPECT_THAT(EditorShellTestAccess::PaintPopupNotice(shell), testing::IsEmpty());
}

TEST(EditorShellTest, PaintPopupDeferredEmptyRampAddAndMoveDoesNotReportAChangedPaint) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "Hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kEmptyGradientTargetSvg));
  ASSERT_THAT(shell.valid(), testing::Eq(true));
  EditorApp& app = EditorShellTestAccess::App(shell);
  RenderWorker& renderer = OpenFillPopupBehindAHeldRender(window, shell);

  const ImVec2 press = RampPoint(shell, 0.25, /*markerBand=*/false);
  const ImVec2 move = RampPoint(shell, 0.75, /*markerBand=*/false);
  RenderToolbarFrame(window, shell, kPaintWidgetCursor, press, /*mouseDown=*/false);
  RenderToolbarFrame(window, shell, kPaintWidgetCursor, press, /*mouseDown=*/true);
  RenderToolbarFrame(window, shell, kPaintWidgetCursor, move, /*mouseDown=*/true);
  RenderToolbarFrame(window, shell, kPaintWidgetCursor, move, /*mouseDown=*/false);

  ReleaseHeldRender(renderer);
  RenderToolbarFrame(window, shell, kPaintWidgetCursor, kPaintFillSwatch, /*mouseDown=*/false);
  app.flushFrame();

  EXPECT_THAT(PopupStopOffsets(shell), testing::Pointwise(testing::DoubleNear(1e-6), {0.25}));
  EXPECT_THAT(app.undoTimeline().entryCount(), testing::Eq(1u));
  EXPECT_THAT(EditorShellTestAccess::PaintPopupNotice(shell), testing::IsEmpty());
}

/// Two rectangles: #target filled with a three-stop gradient, #other with a solid color.
constexpr std::string_view kGradientAndSolidSvg =
    R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64">
<defs><linearGradient id="g"><stop offset="0" stop-color="red"/><stop offset="0.5" stop-color="green"/><stop offset="1" stop-color="blue"/></linearGradient></defs>
<rect id="target" x="4" y="4" width="40" height="40" fill="url(#g)"/>
<rect id="other" x="48" y="4" width="12" height="12" fill="orange"/>
</svg>)svg";

TEST(EditorShellTest, PaintPopupDropsADeferredEditWhenTheSelectionChanges) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "Hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kGradientAndSolidSvg));
  ASSERT_THAT(shell.valid(), testing::Eq(true));
  EditorApp& app = EditorShellTestAccess::App(shell);
  RenderWorker& renderer = OpenFillPopupBehindAHeldRender(window, shell);
  const std::string before(app.document().document().source());
  const std::optional<ImVec2> radial = PaintTypeButtonCenter(3);
  ASSERT_THAT(radial, testing::Ne(std::nullopt));
  ClickToolbar(window, shell, kPaintWidgetCursor, *radial);

  const auto other = app.document().document().querySelector("#other");
  ASSERT_THAT(other, testing::Optional(testing::_));
  app.setSelection(*other);
  ReleaseHeldRender(renderer);
  RenderToolbarFrame(window, shell, kPaintWidgetCursor, kPaintFillSwatch, /*mouseDown=*/false);
  app.flushFrame();
  EXPECT_THAT(std::string(app.document().document().source()), testing::Eq(before));
  EXPECT_THAT(app.undoTimeline().entryCount(), testing::Eq(0u));
}

TEST(EditorShellTest, PaintPopupDropsADeferredEditWhenItCloses) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "Hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kGradientTargetSvg));
  ASSERT_THAT(shell.valid(), testing::Eq(true));
  EditorApp& app = EditorShellTestAccess::App(shell);
  RenderWorker& renderer = OpenFillPopupBehindAHeldRender(window, shell);
  const std::string before(app.document().document().source());
  const std::optional<ImVec2> radial = PaintTypeButtonCenter(3);
  ASSERT_THAT(radial, testing::Ne(std::nullopt));
  ClickToolbar(window, shell, kPaintWidgetCursor, *radial);

  ImGui::NewFrame();
  ImGui::ClosePopupToLevel(0, /*restore_focus_to_window_under_popup=*/false);
  ImGui::Render();
  RenderToolbarFrame(window, shell, kPaintWidgetCursor, ImVec2(-1.0f, -1.0f), /*mouseDown=*/false);
  ReleaseHeldRender(renderer);
  RenderToolbarFrame(window, shell, kPaintWidgetCursor, ImVec2(-1.0f, -1.0f), /*mouseDown=*/false);
  app.flushFrame();
  EXPECT_THAT(std::string(app.document().document().source()), testing::Eq(before));
}

TEST(EditorShellTest, PaintPopupRunsEveryDeferredDiscreteEdit) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "Hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kGradientTargetSvg));
  ASSERT_THAT(shell.valid(), testing::Eq(true));
  RenderWorker& renderer = OpenFillPopupBehindAHeldRender(window, shell);
  ClickToolbar(window, shell, kPaintWidgetCursor, RampPoint(shell, 0.25, /*markerBand=*/false));
  const std::optional<ImVec2> radial = PaintTypeButtonCenter(3);
  ASSERT_THAT(radial, testing::Ne(std::nullopt));
  ClickToolbar(window, shell, kPaintWidgetCursor, *radial);

  ReleaseHeldRender(renderer);
  RenderToolbarFrame(window, shell, kPaintWidgetCursor, kPaintFillSwatch, /*mouseDown=*/false);
  const PaintPopupController& popup = EditorShellTestAccess::PaintPopup(shell);
  EXPECT_THAT(popup.kind(), testing::Eq(PaintKind::RadialGradient));
  ASSERT_THAT(popup.gradient(), testing::Ne(std::nullopt));
  EXPECT_THAT(popup.gradient()->stops, testing::SizeIs(4u));
}

TEST(EditorShellTest, PaintPopupDeferredStopDragReadsTheCurrentStops) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "Hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kGradientTargetSvg));
  ASSERT_THAT(shell.valid(), testing::Eq(true));
  EditorShellTestAccess::ConfigureViewport(shell, Box2d::FromXYWH(0.0, 0.0, 120.0, 80.0));
  EditorApp& app = EditorShellTestAccess::App(shell);
  OpenFillPopupOnTarget(window, shell);

  const ImVec2 grab = RampPoint(shell, 0.01, /*markerBand=*/true);
  RenderToolbarFrame(window, shell, kPaintWidgetCursor, grab, /*mouseDown=*/false);
  RenderToolbarFrame(window, shell, kPaintWidgetCursor, grab, /*mouseDown=*/true);
  ASSERT_TRUE(EditorShellTestAccess::PaintPopup(shell).draggingStop());

  // INVARIANT: Insert before the first drag move so a stale stop index would move the wrong stop.
  RenderWorker& renderer = EditorShellTestAccess::BeginHeldRender(shell);
  ASSERT_TRUE(renderer.isBusy());
  RenderToolbarFrame(window, shell, kPaintWidgetCursor, RampPoint(shell, 0.4, true), true);
  ASSERT_THAT(AddGradientStop(app, PaintProperty::Fill, 0.3),
              testing::Eq(PaintEditResult::Applied));
  app.flushFrame();
  ReleaseHeldRender(renderer);
  RenderToolbarFrame(window, shell, kPaintWidgetCursor, RampPoint(shell, 0.4, true), true);

  RenderToolbarFrame(window, shell, kPaintWidgetCursor, RampPoint(shell, 0.9, true), true);
  RenderToolbarFrame(window, shell, kPaintWidgetCursor, RampPoint(shell, 0.9, true), false);
  app.flushFrame();
  const std::string source(app.document().document().source());
  EXPECT_THAT(source, testing::ContainsRegex(R"(offset="0\.3[0-9]*" stop-color=)"));
  EXPECT_THAT(source, testing::ContainsRegex(R"(offset="0\.9[0-9]*" stop-color="red")"));
}

TEST(EditorShellTest, PaintPopupQueuesStopMovesBehindADeferredRampPress) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "Hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kGradientTargetSvg));
  ASSERT_THAT(shell.valid(), testing::Eq(true));
  EditorShellTestAccess::ConfigureViewport(shell, Box2d::FromXYWH(0.0, 0.0, 120.0, 80.0));
  EditorApp& app = EditorShellTestAccess::App(shell);
  RenderWorker& renderer = OpenFillPopupBehindAHeldRender(window, shell);

  const ImVec2 grab = RampPoint(shell, 0.01, /*markerBand=*/true);
  RenderToolbarFrame(window, shell, kPaintWidgetCursor, grab, /*mouseDown=*/false);
  RenderToolbarFrame(window, shell, kPaintWidgetCursor, grab, /*mouseDown=*/true);
  RenderToolbarFrame(window, shell, kPaintWidgetCursor, RampPoint(shell, 0.8, /*markerBand=*/true),
                     /*mouseDown=*/true);
  RenderToolbarFrame(window, shell, kPaintWidgetCursor, RampPoint(shell, 0.8, /*markerBand=*/true),
                     /*mouseDown=*/false);
  EXPECT_THAT(EditorShellTestAccess::PaintPopup(shell).draggingStop(), testing::IsFalse());

  ReleaseHeldRender(renderer);
  RenderToolbarFrame(window, shell, kPaintWidgetCursor, kPaintFillSwatch, /*mouseDown=*/false);
  app.flushFrame();

  EXPECT_THAT(std::string(app.document().document().source()),
              testing::ContainsRegex(R"(offset="0\.8[0-9]*" stop-color="red")"));
  EXPECT_THAT(EditorShellTestAccess::PaintPopup(shell).draggingStop(), testing::IsFalse());
  EXPECT_THAT(app.undoTimeline().entryCount(), testing::Eq(1u));
}

TEST(EditorShellTest, PaintPopupKeepsDeferredEditsQueuedWhenTheRendererTurnsBusy) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "Hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kGradientTargetSvg));
  ASSERT_THAT(shell.valid(), testing::Eq(true));
  EditorApp& app = EditorShellTestAccess::App(shell);
  RenderWorker& renderer = OpenFillPopupBehindAHeldRender(window, shell);
  // INVARIANT: Start rendering between applying the first queued edit and flushing it.
  EditorShellTestAccess::RunPaintPopupEdit(
      shell,
      [&] {
        ASSERT_THAT(AddGradientStop(app, PaintProperty::Fill, 0.25),
                    testing::Eq(PaintEditResult::Applied));
        EditorShellTestAccess::BeginHeldRender(shell);
        EditorShellTestAccess::FlushPaintPopupEdit(shell);
      },
      /*valueControl=*/0);
  const std::optional<ImVec2> radial = PaintTypeButtonCenter(3);
  ASSERT_THAT(radial, testing::Ne(std::nullopt));
  ClickToolbar(window, shell, kPaintWidgetCursor, *radial);

  ReleaseHeldRender(renderer);
  RenderToolbarFrame(window, shell, kPaintWidgetCursor, kPaintFillSwatch, /*mouseDown=*/false);
  ASSERT_TRUE(renderer.isBusy());
  ReleaseHeldRender(renderer);
  RenderToolbarFrame(window, shell, kPaintWidgetCursor, kPaintFillSwatch, /*mouseDown=*/false);
  const PaintPopupController& popup = EditorShellTestAccess::PaintPopup(shell);
  EXPECT_THAT(popup.kind(), testing::Eq(PaintKind::RadialGradient));
  ASSERT_THAT(popup.gradient(), testing::Ne(std::nullopt));
  EXPECT_THAT(popup.gradient()->stops, testing::SizeIs(4u));
}

/// Number of gradient stops in the document source.
std::size_t SourceStopCount(EditorApp& app) {
  const std::string source(app.document().document().source());
  std::size_t count = 0;
  for (std::size_t at = source.find("<stop"); at != std::string::npos;
       at = source.find("<stop", at + 1)) {
    ++count;
  }
  return count;
}

// A stop dragged off the ramp and released while the renderer is busy defers its removal. A
// shape press before the renderer is idle still removes it, inside the stop drag's undo step,
// and the shape is a separate step.
TEST(EditorShellTest, ShapePressFinishesADeferredStopRemovalFirst) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "Hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kGradientTargetSvg));
  ASSERT_THAT(shell.valid(), testing::Eq(true));
  EditorShellTestAccess::ConfigureViewport(shell, Box2d::FromXYWH(0.0, 0.0, 120.0, 80.0));
  EditorApp& app = EditorShellTestAccess::App(shell);
  // Pick the rectangle tool first: tool shortcuts do not fire while the popup is open.
  DriveGlobalShortcut(shell, {ImGuiKey_M});
  OpenFillPopupOnTarget(window, shell);
  ASSERT_THAT(SourceStopCount(app), testing::Eq(3u));

  // Drag the green stop off the ramp while the renderer is idle.
  const ImVec2 grab = RampPoint(shell, 0.5, /*markerBand=*/true);
  const ImVec2 off(grab.x, grab.y + 60.0f);
  RenderToolbarFrame(window, shell, kPaintWidgetCursor, grab, /*mouseDown=*/false);
  RenderToolbarFrame(window, shell, kPaintWidgetCursor, grab, /*mouseDown=*/true);
  RenderToolbarFrame(window, shell, kPaintWidgetCursor, off, /*mouseDown=*/true);
  RenderToolbarFrame(window, shell, kPaintWidgetCursor, off, /*mouseDown=*/true);
  ASSERT_TRUE(EditorShellTestAccess::PaintPopup(shell).dragDetached());

  // Release it while the renderer is busy, so the removal waits.
  RenderWorker& renderer = EditorShellTestAccess::BeginHeldRender(shell);
  ASSERT_TRUE(renderer.isBusy());
  RenderToolbarFrame(window, shell, kPaintWidgetCursor, off, /*mouseDown=*/true);
  RenderToolbarFrame(window, shell, kPaintWidgetCursor, off, /*mouseDown=*/false);
  ASSERT_TRUE(app.undoGestureOpen());
  ASSERT_THAT(SourceStopCount(app), testing::Eq(3u));

  // Press the rectangle tool on the canvas before the renderer is idle, with another thread
  // reading the document as a drawing renderer does: the press waits for it.
  {
    svg::SVGDocument& document = app.document().document();
    document.setThreadingMode(svg::ThreadingMode::ConcurrentDom);
    DocumentReadHolder reader(document, /*releaseForAWaitingWriter=*/true);
    shell.queueDocumentSpaceReplayInputForTesting(
        {.documentPoint = Vector2d(46, 6), .leftMouseDown = true, .leftMousePressed = true});
    EditorShellTestAccess::ApplyPendingDocumentSpaceReplayInput(shell);
    reader.release();
    EXPECT_TRUE(reader.writerWaited()) << "the press waited for the reading thread";
  }
  EXPECT_FALSE(app.undoGestureOpen());
  ReleaseHeldRender(renderer);
  ApplyReplayPointer(shell, {.documentPoint = Vector2d(60, 30), .leftMouseDown = true});
  ApplyReplayPointer(shell, {.documentPoint = Vector2d(60, 30), .leftMouseReleased = true});
  RunIdleFramesToQuiescence(window, shell, 2);
  RenderToolbarFrame(window, shell, kPaintWidgetCursor, kPaintFillSwatch, /*mouseDown=*/false);
  ASSERT_THAT(std::string(app.document().document().source()),
              testing::HasSubstr(R"( height="24")"));
  EXPECT_THAT(SourceStopCount(app), testing::Eq(2u)) << "the stop dragged off is removed";

  UndoOnce(window, shell);
  EXPECT_THAT(std::string(app.document().document().source()),
              testing::Not(testing::HasSubstr(R"( height="24")")));
  EXPECT_THAT(SourceStopCount(app), testing::Eq(2u)) << "the removal is not the shape's step";
  UndoOnce(window, shell);
  EXPECT_THAT(SourceStopCount(app), testing::Eq(3u));
}

// When the stop removal still cannot run at the shape press, because edits keep queueing, the
// press records the gesture with what landed and the popup says the rest was not applied. The
// removal's later end then edits nothing, rather than the drawn shape, and the shape stays its own
// undo step.
TEST(EditorShellTest, ShapePressDropsPopupWorkThatCannotRunWithANotice) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "Hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kGradientTargetSvg));
  ASSERT_THAT(shell.valid(), testing::Eq(true));
  EditorShellTestAccess::ConfigureViewport(shell, Box2d::FromXYWH(0.0, 0.0, 120.0, 80.0));
  EditorApp& app = EditorShellTestAccess::App(shell);
  DriveGlobalShortcut(shell, {ImGuiKey_M});
  OpenFillPopupOnTarget(window, shell);
  ASSERT_THAT(SourceStopCount(app), testing::Eq(3u));

  // Drag the green stop off the ramp, and release it while the renderer is busy.
  const ImVec2 grab = RampPoint(shell, 0.5, /*markerBand=*/true);
  const ImVec2 off(grab.x, grab.y + 60.0f);
  RenderToolbarFrame(window, shell, kPaintWidgetCursor, grab, /*mouseDown=*/false);
  RenderToolbarFrame(window, shell, kPaintWidgetCursor, grab, /*mouseDown=*/true);
  RenderToolbarFrame(window, shell, kPaintWidgetCursor, off, /*mouseDown=*/true);
  RenderToolbarFrame(window, shell, kPaintWidgetCursor, off, /*mouseDown=*/true);
  ASSERT_TRUE(EditorShellTestAccess::PaintPopup(shell).dragDetached());
  RenderWorker& renderer = EditorShellTestAccess::BeginHeldRender(shell);
  ASSERT_TRUE(renderer.isBusy());
  RenderToolbarFrame(window, shell, kPaintWidgetCursor, off, /*mouseDown=*/true);
  RenderToolbarFrame(window, shell, kPaintWidgetCursor, off, /*mouseDown=*/false);
  ASSERT_TRUE(app.undoGestureOpen());

  // An edit is queued and the forced run gets no flush rounds, so its gesture end stays deferred.
  const std::optional<svg::SVGElement> target = app.document().document().querySelector("#target");
  ASSERT_THAT(target, testing::Ne(std::nullopt));
  app.applyMutation(EditorCommand::SetAttributeCommand(*target, "data-queued", "1"));
  EditorShellTestAccess::SetForcedPaintPopupFlushRounds(shell, 0);
  shell.queueDocumentSpaceReplayInputForTesting(
      {.documentPoint = Vector2d(46, 6), .leftMouseDown = true, .leftMousePressed = true});
  EditorShellTestAccess::ApplyPendingDocumentSpaceReplayInput(shell);
  EditorShellTestAccess::SetForcedPaintPopupFlushRounds(shell, 4);
  EXPECT_FALSE(app.undoGestureOpen()) << "the press records the gesture with what landed";
  EXPECT_THAT(EditorShellTestAccess::PaintPopupNotice(shell),
              testing::HasSubstr("Some edits were not applied"));

  ReleaseHeldRender(renderer);
  ApplyReplayPointer(shell, {.documentPoint = Vector2d(60, 30), .leftMouseDown = true});
  ApplyReplayPointer(shell, {.documentPoint = Vector2d(60, 30), .leftMouseReleased = true});
  RunIdleFramesToQuiescence(window, shell, 2);
  RenderToolbarFrame(window, shell, kPaintWidgetCursor, kPaintFillSwatch, /*mouseDown=*/false);
  EXPECT_FALSE(EditorShellTestAccess::PaintPopup(shell).draggingStop());
  ASSERT_THAT(std::string(app.document().document().source()),
              testing::HasSubstr(R"( height="24")"));
  EXPECT_THAT(SourceStopCount(app), testing::Eq(3u))
      << "the dropped removal edits neither the target nor the drawn shape";

  UndoOnce(window, shell);
  EXPECT_THAT(std::string(app.document().document().source()),
              testing::Not(testing::HasSubstr(R"( height="24")")))
      << "the shape is its own step";
  EXPECT_THAT(SourceStopCount(app), testing::Eq(3u));
}

TEST(EditorShellTest, PaintPopupQueuesANewEditBehindWaitingOnes) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "Hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kGradientTargetSvg));
  ASSERT_THAT(shell.valid(), testing::Eq(true));
  EditorApp& app = EditorShellTestAccess::App(shell);
  RenderWorker& renderer = OpenFillPopupBehindAHeldRender(window, shell);
  std::vector<std::string> ran;
  EditorShellTestAccess::RunPaintPopupEdit(
      shell,
      [&] {
        ran.push_back("first");
        ASSERT_THAT(AddGradientStop(app, PaintProperty::Fill, 0.25),
                    testing::Eq(PaintEditResult::Applied));
        EditorShellTestAccess::BeginHeldRender(shell);
        EditorShellTestAccess::FlushPaintPopupEdit(shell);
      },
      /*valueControl=*/0);
  EditorShellTestAccess::RunPaintPopupEdit(shell, [&] { ran.push_back("second"); }, 0);
  ReleaseHeldRender(renderer);
  RenderToolbarFrame(window, shell, kPaintWidgetCursor, kPaintFillSwatch, /*mouseDown=*/false);
  ASSERT_THAT(ran, testing::ElementsAre("first"));

  // INVARIANT: A new edit in this frame must not overtake the queued edit.
  EditorShellTestAccess::RunPaintPopupEdit(shell, [&] { ran.push_back("third"); }, 0);
  ReleaseHeldRender(renderer);
  RenderToolbarFrame(window, shell, kPaintWidgetCursor, kPaintFillSwatch, /*mouseDown=*/false);
  EXPECT_THAT(ran, testing::ElementsAre("first", "second", "third"));
}

TEST(EditorShellTest, PaintPopupDeferredRampPressAfterASwitchToSolidDoesNothing) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "Hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kGradientTargetSvg));
  ASSERT_THAT(shell.valid(), testing::Eq(true));
  EditorApp& app = EditorShellTestAccess::App(shell);
  RenderWorker& renderer = OpenFillPopupBehindAHeldRender(window, shell);
  const std::optional<ImVec2> solid = PaintTypeButtonCenter(1);
  ASSERT_THAT(solid, testing::Ne(std::nullopt));
  ClickToolbar(window, shell, kPaintWidgetCursor, *solid);
  ClickToolbar(window, shell, kPaintWidgetCursor, RampPoint(shell, 0.25, /*markerBand=*/false));

  ReleaseHeldRender(renderer);
  RenderToolbarFrame(window, shell, kPaintWidgetCursor, kPaintFillSwatch, /*mouseDown=*/false);
  app.flushFrame();
  EXPECT_THAT(EditorShellTestAccess::PaintPopup(shell).kind(), testing::Eq(PaintKind::Solid));
  EXPECT_FALSE(EditorShellTestAccess::PaintPopup(shell).draggingStop());
  EXPECT_THAT(app.undoTimeline().entryCount(), testing::Eq(1u));
}

/// A rectangle filled with a solid color, alone in the document.
constexpr std::string_view kSolidTargetSvg =
    R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64">
<rect id="target" x="4" y="4" width="40" height="40" fill="orange"/>
</svg>)svg";

TEST(EditorShellTest, PaintPopupDeferredPickerColorAfterASwitchToAGradientDoesNothing) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "Hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kSolidTargetSvg));
  ASSERT_THAT(shell.valid(), testing::Eq(true));
  EditorApp& app = EditorShellTestAccess::App(shell);
  RenderWorker& renderer = OpenFillPopupBehindAHeldRender(window, shell);
  const std::optional<ImVec2> linear = PaintTypeButtonCenter(2);
  ASSERT_THAT(linear, testing::Ne(std::nullopt));
  ClickToolbar(window, shell, kPaintWidgetCursor, *linear);
  const std::optional<ImVec2> picker = SolidPaintPickerPoint(ImVec2(30.0f, 30.0f));
  ASSERT_THAT(picker, testing::Ne(std::nullopt));
  ClickToolbar(window, shell, kPaintWidgetCursor, *picker);

  ReleaseHeldRender(renderer);
  RenderToolbarFrame(window, shell, kPaintWidgetCursor, kPaintFillSwatch, /*mouseDown=*/false);
  RenderToolbarFrame(window, shell, kPaintWidgetCursor, kPaintFillSwatch, /*mouseDown=*/false);
  app.flushFrame();
  EXPECT_THAT(EditorShellTestAccess::PaintPopup(shell).kind(),
              testing::Eq(PaintKind::LinearGradient));
  EXPECT_THAT(std::string(app.document().document().source()),
              testing::HasSubstr("fill: url(#target-fill)"));
}

TEST(EditorShellTest, PaintPopupFullQueuePreservesValuesAndRefusesOverflow) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "Hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kGradientTargetSvg));
  ASSERT_THAT(shell.valid(), testing::Eq(true));
  RenderWorker& renderer = OpenFillPopupBehindAHeldRender(window, shell);
  std::vector<int> ran;
  for (int control = 1; control <= 16; ++control) {
    EditorShellTestAccess::RunPaintPopupEdit(
        shell, [&ran, control] { ran.push_back(control); }, static_cast<ImGuiID>(control));
  }
  EditorShellTestAccess::RunPaintPopupEdit(shell, [&ran] { ran.push_back(0); }, 0);

  ReleaseHeldRender(renderer);
  RenderToolbarFrame(window, shell, kPaintWidgetCursor, kPaintFillSwatch, /*mouseDown=*/false);
  EXPECT_THAT(ran, testing::SizeIs(16u));
  EXPECT_THAT(ran, testing::ElementsAre(1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16));
  EXPECT_THAT(EditorShellTestAccess::PaintPopupNotice(shell), testing::Not(testing::IsEmpty()));
}

TEST(EditorShellTest, PaintPopupFullQueueRefusesADiscreteEditWithANotice) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "Hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kGradientTargetSvg));
  ASSERT_THAT(shell.valid(), testing::Eq(true));
  RenderWorker& renderer = OpenFillPopupBehindAHeldRender(window, shell);
  int ran = 0;
  for (int edit = 0; edit < 17; ++edit) {
    EditorShellTestAccess::RunPaintPopupEdit(shell, [&ran] { ++ran; }, 0);
  }
  EXPECT_THAT(EditorShellTestAccess::PaintPopupNotice(shell), testing::Not(testing::IsEmpty()));

  ReleaseHeldRender(renderer);
  RenderToolbarFrame(window, shell, kPaintWidgetCursor, kPaintFillSwatch, /*mouseDown=*/false);
  EXPECT_THAT(ran, testing::Eq(16));
}

TEST(EditorShellTest, PaintPopupClosedAfterItsDraggedStopDisappearsLeavesNoGestureOpen) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "Hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kGradientTargetSvg));
  ASSERT_THAT(shell.valid(), testing::Eq(true));
  EditorApp& app = EditorShellTestAccess::App(shell);
  OpenFillPopupOnTarget(window, shell);

  const ImVec2 grab = RampPoint(shell, 0.99, /*markerBand=*/true);
  RenderToolbarFrame(window, shell, kPaintWidgetCursor, grab, /*mouseDown=*/false);
  RenderToolbarFrame(window, shell, kPaintWidgetCursor, grab, /*mouseDown=*/true);
  ASSERT_TRUE(EditorShellTestAccess::PaintPopup(shell).draggingStop());

  ASSERT_THAT(RemoveGradientStop(app, PaintProperty::Fill, 2),
              testing::Eq(PaintEditResult::Applied));
  app.flushFrame();
  RenderToolbarFrame(window, shell, kPaintWidgetCursor, grab, /*mouseDown=*/true);
  EXPECT_FALSE(EditorShellTestAccess::PaintPopup(shell).draggingStop());

  // INVARIANT: Keep the button held so closing the popup must end the gesture.
  ImGui::GetIO().AddMouseButtonEvent(0, true);
  ImGui::NewFrame();
  ImGui::ClosePopupToLevel(0, /*restore_focus_to_window_under_popup=*/false);
  ImGui::Render();
  RenderToolbarFrame(window, shell, kPaintWidgetCursor, ImVec2(-1.0f, -1.0f), /*mouseDown=*/false);
  EXPECT_FALSE(app.undoGestureOpen());
}

TEST(EditorShellTest, PaintKeysRefuseReadOnlyPaintWithoutChangingAnything) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "Hidden editor window is unavailable on this host";
  }
  constexpr std::string_view kSource =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64">
<style>#locked { fill: orange !important }</style>
<rect id="locked" x="4" y="4" width="40" height="40" stroke="green"/>
</svg>)svg";
  EditorShell shell(window, OptionsWithSource(kSource));
  ASSERT_THAT(shell.valid(), testing::Eq(true));
  EditorApp& app = EditorShellTestAccess::App(shell);
  svg::SVGDocument& document = app.document().document();
  app.setSelection(*document.querySelector("#locked"));
  RenderToolbarFrame(window, shell, kPaintWidgetCursor, ImVec2(-1.0f, -1.0f), /*mouseDown=*/false);
  const std::string before(document.source());
  const ActivePaintStyle paintBefore = app.activePaintStyle();

  for (const ImGuiKey key : {ImGuiKey_D, ImGuiKey_Slash}) {
    DriveGlobalShortcut(shell, {key});
    app.flushFrame();
    EXPECT_THAT(std::string(document.source()), testing::Eq(before)) << ImGui::GetKeyName(key);
    EXPECT_THAT(app.undoTimeline().entryCount(), testing::Eq(0u)) << ImGui::GetKeyName(key);
    EXPECT_THAT(app.activePaintStyle().fill, testing::Eq(paintBefore.fill))
        << ImGui::GetKeyName(key);
    EXPECT_THAT(app.activePaintStyle().stroke, testing::Eq(paintBefore.stroke))
        << ImGui::GetKeyName(key);
  }
}

TEST(EditorShellTest, NoneKeyClearsPaintWhileOtherEditsAreQueued) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "Hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kGradientTargetSvg));
  ASSERT_THAT(shell.valid(), testing::Eq(true));
  EditorApp& app = EditorShellTestAccess::App(shell);
  svg::SVGDocument& document = app.document().document();
  app.setSelection(*document.querySelector("#target"));
  ASSERT_TRUE(app.setStylePropertyOnSelection("opacity", "0.5"));
  ASSERT_TRUE(app.document().hasPendingMutations());

  DriveGlobalShortcut(shell, {ImGuiKey_Slash});
  app.flushFrame();
  const std::string style(*document.querySelector("#target")->getAttribute("style"));
  EXPECT_THAT(style, testing::HasSubstr("fill: none"));
  EXPECT_THAT(style, testing::HasSubstr("opacity: 0.5"));
  EXPECT_THAT(app.activePaintStyle().fill, testing::Eq("none"));
}

/// Capture a frame of the toolbar paint widget and its open popup. The host window matches
/// \ref RenderToolbarFrame, since a popup belongs to the window that opened it.
svg::RendererBitmap CapturePaintPopupFrame(gui::EditorWindow& window, EditorShell& shell,
                                           const ImVec2& cursor) {
  ExpectPresentationSlot(window);
  ImGuiIO& io = ImGui::GetIO();
  io.AddMousePosEvent(-1.0f, -1.0f);
  io.AddMouseButtonEvent(0, false);
  window.beginFrame();
  constexpr ImGuiWindowFlags kHostFlags =
      ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoSavedSettings;
  ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f), ImGuiCond_Always);
  ImGui::SetNextWindowSize(ImVec2(220.0f, 100.0f), ImGuiCond_Always);
  ImGui::Begin("EditorShellToolbarMouseHost", nullptr, kHostFlags);
  ImGui::SetCursorScreenPos(cursor);
  EditorShellTestAccess::RenderFillStrokeToolbarWidget(shell);
  ImGui::End();
  return window.endFrameAndReadPixels();
}

/// Render popup frames until the gradient ramp preview from the render worker has landed.
bool SettleGradientRampPreview(gui::EditorWindow& window, EditorShell& shell,
                               const ImVec2& cursor) {
  return tests::WaitUntil([&] {
    RenderToolbarFrame(window, shell, cursor, ImVec2(-1.0f, -1.0f), /*mouseDown=*/false);
    EditorShellTestAccess::PollAuxiliaryPreviewResult(shell);
    return EditorShellTestAccess::GradientRampPreviewSettled(shell);
  });
}

TEST(EditorShellTest, GradientRampKeepsItsLastPreviewUntilTheNextLands) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "Hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kGradientTargetSvg));
  ASSERT_THAT(shell.valid(), testing::Eq(true));
  EditorApp& app = EditorShellTestAccess::App(shell);
  OpenFillPopupOnTarget(window, shell);
  ASSERT_TRUE(SettleGradientRampPreview(window, shell, kPaintWidgetCursor));
  const ImTextureID settled = EditorShellTestAccess::GradientRampPreviewTexture(shell);
  ASSERT_NE(settled, ImTextureID{});
  RenderToolbarFrame(window, shell, kPaintWidgetCursor, ImVec2(-1.0f, -1.0f), /*mouseDown=*/false);
  ASSERT_TRUE(DrawDataContainsTexture(settled));

  ASSERT_THAT(SetGradientStopColor(app, PaintProperty::Fill, 1, css::RGBA(0, 0, 0, 255)),
              testing::Eq(PaintEditResult::Applied));
  app.flushFrame();
  RenderToolbarFrame(window, shell, kPaintWidgetCursor, ImVec2(-1.0f, -1.0f), /*mouseDown=*/false);
  EXPECT_TRUE(EditorShellTestAccess::GradientRampPreviewInFlight(shell));
  EXPECT_TRUE(DrawDataContainsTexture(settled));
}

TEST(EditorShellTest, GradientRampDoesNotRetryAFailedPreview) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "Hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kGradientTargetSvg));
  ASSERT_THAT(shell.valid(), testing::Eq(true));
  OpenFillPopupOnTarget(window, shell);
  ASSERT_TRUE(EditorShellTestAccess::GradientRampPreviewInFlight(shell));
  EditorShellTestAccess::FailGradientRampPreview(shell);

  // INVARIANT: Consume the failed request before checking for unintended retries.
  RenderWorker& renderer = EditorShellTestAccess::Renderer(shell);
  ASSERT_TRUE(tests::WaitUntil([&] { return renderer.pollSampleThumbnailResult().has_value(); }));
  for (int frame = 0; frame < 3; ++frame) {
    RenderToolbarFrame(window, shell, kPaintWidgetCursor, ImVec2(-1.0f, -1.0f),
                       /*mouseDown=*/false);
    EXPECT_FALSE(EditorShellTestAccess::GradientRampPreviewInFlight(shell)) << "frame " << frame;
  }
}

TEST(EditorShellTest, PaintPopupScreenshots) {
  gui::EditorWindow window(TestWindowOptions({
      .title = "Paint popup screenshots",
      .initialWidth = 640,
      .initialHeight = 480,
      .forceOffscreenRenderTarget = true,
      .enableFramebufferReadback = true,
  }));
  if (!window.valid()) {
    GTEST_SKIP() << "Hidden editor window is unavailable on this host";
  }
  constexpr std::string_view kSource =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64">
<style>#locked { fill: orange !important }</style>
<defs><linearGradient id="g"><stop offset="0" stop-color="#e0306a"/><stop offset="0.6" stop-color="#f6c343" stop-opacity="0.7"/><stop offset="1" stop-color="#2464d8"/></linearGradient></defs>
<rect id="target" x="4" y="4" width="40" height="40" fill="url(#g)"/>
<rect id="locked" x="48" y="4" width="10" height="10"/>
</svg>)svg";
  EditorShell shell(window, OptionsWithSource(kSource));
  ASSERT_THAT(shell.valid(), testing::Eq(true));
  EditorApp& app = EditorShellTestAccess::App(shell);
  svg::SVGDocument& document = app.document().document();
  app.setSelection(*document.querySelector("#target"));
  constexpr ImVec2 kWidgetCursor(20.0f, 40.0f);
  constexpr ImVec2 kFillSwatch(28.0f, 48.0f);
  ClickToolbar(window, shell, kWidgetCursor, kFillSwatch);
  ASSERT_TRUE(SettleGradientRampPreview(window, shell, kWidgetCursor));
  ClickToolbar(window, shell, kWidgetCursor, RampPoint(shell, 0.6, /*markerBand=*/true));
  ASSERT_THAT(EditorShellTestAccess::PaintPopup(shell).selectedStop(), testing::Optional(1u));
  WriteEditorScreenshot(CapturePaintPopupFrame(window, shell, kWidgetCursor),
                        "paint_popup_linear.png");

  const std::optional<ImVec2> radial = PaintTypeButtonCenter(3);
  ASSERT_THAT(radial, testing::Ne(std::nullopt));
  ClickToolbar(window, shell, kWidgetCursor, *radial);
  ASSERT_TRUE(SettleGradientRampPreview(window, shell, kWidgetCursor));
  WriteEditorScreenshot(CapturePaintPopupFrame(window, shell, kWidgetCursor),
                        "paint_popup_radial.png");

  app.setSelection(*document.querySelector("#locked"));
  RenderToolbarFrame(window, shell, kWidgetCursor, ImVec2(-1.0f, -1.0f), /*mouseDown=*/false);
  EXPECT_THAT(EditorShellTestAccess::PaintPopup(shell).kind(), testing::Eq(PaintKind::ReadOnly));
  WriteEditorScreenshot(CapturePaintPopupFrame(window, shell, kWidgetCursor),
                        "paint_popup_read_only.png");
}

TEST(EditorShellTest, FillAndStrokeForegroundWidgetScreenshots) {
  gui::EditorWindow window(TestWindowOptions({
      .title = "Fill and Stroke foreground screenshots",
      .initialWidth = 640,
      .initialHeight = 480,
      .forceOffscreenRenderTarget = true,
      .enableFramebufferReadback = true,
  }));
  if (!window.valid()) {
    GTEST_SKIP() << "Hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_THAT(shell.valid(), testing::Eq(true));
  constexpr ImVec2 kWidgetCursor(20.0f, 40.0f);
  WriteEditorScreenshot(CapturePaintWidgetFrame(window, shell, kWidgetCursor),
                        "fill_stroke_fill_active.png");
  ClickToolbar(window, shell, kWidgetCursor, ImVec2(57.0f, 76.0f));
  ASSERT_THAT(EditorShellTestAccess::ActivePaintTargetIsStroke(shell), testing::Eq(true));
  WriteEditorScreenshot(CapturePaintWidgetFrame(window, shell, kWidgetCursor),
                        "fill_stroke_stroke_active.png");
}

namespace {

ImGuiWindow* ActiveSourceCompletionWindow() {
  for (ImGuiWindow* item : ImGui::GetCurrentContext()->Windows) {
    if (item->Active && !item->Hidden &&
        std::string_view(item->Name).starts_with("TextEditorAutocomplete##")) {
      return item;
    }
  }
  return nullptr;
}

svg::RendererBitmap CropSuggestionWindow(const svg::RendererBitmap& image, ImRect bounds,
                                         ImVec2 displaySize) {
  const auto pixel = [](float coordinate, float display, int extent) {
    return std::clamp(static_cast<int>(coordinate * extent / display), 0, extent);
  };
  const Vector2i origin(pixel(bounds.Min.x, displaySize.x, image.dimensions.x),
                        pixel(bounds.Min.y, displaySize.y, image.dimensions.y));
  const Vector2i limit(pixel(bounds.Max.x, displaySize.x, image.dimensions.x),
                       pixel(bounds.Max.y, displaySize.y, image.dimensions.y));
  return tests::CropBitmap(image, origin, limit - origin);
}

}  // namespace

TEST(EditorShellTest, SvgAndCssSourcePaletteScreenshot) {
  constexpr std::string_view kSource = R"SVG(<svg xmlns="http://www.w3.org/2000/svg"
     class="aurora" viewBox="0 0 480 240">
  <style>
    @import url("palette.css") layer(base);

    .aurora {
      --glow: #76e6c5;
      --edge: #ffab85;
    }

    .ribbon {
      fill: url(#spectrum);
      stroke: var(--edge);
      stroke-width: 3px;
      stroke-dasharray: 8px 4px;
      stroke-dashoffset: 2px;
      stroke-dashoffset: calc(12px - 10px);
    }
  </style>

  <defs>
    <linearGradient id="spectrum" x2="100%" y2="100%">
      <stop offset="0%" stop-color="#7068df"/>
      <stop offset="100%" stop-color="var(--glow)"/>
    </linearGradient>
  </defs>
  <g transform="translate(20 16)">
    <path class="ribbon" d="M0 116 Q96 12 210 80 T440 50 L440 170 Q180 92 0 180 Z"/>
  </g>
</svg>)SVG";
  constexpr int kWidth = 760;
  constexpr int kHeight = 475;
  gui::EditorWindow window(TestWindowOptions({
      .title = "SVG and CSS source palette",
      .initialWidth = kWidth,
      .initialHeight = kHeight,
      .forceOffscreenRenderTarget = true,
      .enableFramebufferReadback = true,
  }));
  if (!window.valid()) {
    GTEST_SKIP() << "Hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_TRUE(shell.valid());
  EditorShellTestAccess::SetSourcePaneVisible(shell, true);
  TextEditor& editor = EditorShellTestAccess::Source(shell);
  editor.setText(kSource);
  editor.setShowWhitespaces(false);
  editor.setCursorPosition(Coordinates(0, 0));
  const auto paint = [&] {
    window.beginFrame();
    EditorShellTestAccess::RenderSourcePane(shell, 0, kHeight, kWidth, window.editorFonts().code);
  };
  paint();
  window.endFrame();
  paint();
  const auto pixels = window.endFrameAndReadPixels();
  ASSERT_FALSE(pixels.empty());
  EXPECT_THAT(editor.getText(), testing::Eq(kSource));
  WriteEditorScreenshot(pixels, "svg_css_source_palette.png");
}

TEST(EditorShellTest, CssSourceColoringAndCompletionScreenshot) {
  gui::EditorWindow window(TestWindowOptions({
      .title = "CSS source coloring and completion screenshot",
      .initialWidth = 900,
      .initialHeight = 640,
      .forceOffscreenRenderTarget = true,
      .enableFramebufferReadback = true,
  }));
  if (!window.valid()) {
    GTEST_SKIP() << "Hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_THAT(shell.valid(), testing::Eq(true));
  ImGui::GetIO().ConfigInputTrickleEventQueue = false;
  EditorShellTestAccess::SetSourcePaneVisible(shell, true);
  TextEditor& source = EditorShellTestAccess::Source(shell);
  constexpr std::string_view kCssLine = ".card { fill: n }";
  constexpr std::string_view kSource = R"(<svg xmlns="http://www.w3.org/2000/svg">
  <style>
    .card { fill: n }
  </style>
  <rect class="card" width="80" height="60" style="stroke: #222"/>
</svg>)";
  source.setText(kSource);
  // INVARIANT: Include the source line's four-space indent when placing the cursor.
  source.setCursorPosition(Coordinates(2, static_cast<int>(kCssLine.find("fill: n") + 7 + 4)));
  source.setActiveAutocomplete(true);

  const auto drawSource = [&] {
    if (ImGuiWindow* sourceWindow = FindSourceEditorWindow()) {
      ImGui::FocusWindow(sourceWindow);
    }
    EditorShellTestAccess::RenderSourcePane(shell, 0.0f, 640.0f, 680.0f, window.editorFonts().code);
  };
  window.beginFrame();
  drawSource();
  window.endFrame();
  ASSERT_NE(FindSourceEditorWindow(), nullptr);
  ImGui::FocusWindow(FindSourceEditorWindow());
  ImGui::GetIO().AddInputCharacter('o');
  window.beginFrame();
  drawSource();
  window.endFrame();
  window.beginFrame();
  drawSource();
  ASSERT_TRUE(source.isAutocompleteOpen());
  window.endFrame();
  window.beginFrame();
  drawSource();
  const ImGuiWindow* popup = ActiveSourceCompletionWindow();
  ASSERT_THAT(popup, testing::NotNull());
  const ImRect bounds = popup->Rect();
  const ImVec2 displaySize = ImGui::GetIO().DisplaySize;
  const svg::RendererBitmap screenshot = window.endFrameAndReadPixels();
  ASSERT_FALSE(screenshot.empty());

  // INVARIANT: Draw the reference suggestion explicitly above the editor so the comparison
  // detects a popup hidden by ordinary focus ordering.
  window.beginFrame();
  drawSource();
  ImGuiWindow* referenceWindow = ActiveSourceCompletionWindow();
  ASSERT_THAT(referenceWindow, testing::NotNull());
  ImGui::BringWindowToDisplayFront(referenceWindow);
  const auto reference = window.endFrameAndReadPixels();
  ASSERT_THAT(reference.dimensions, testing::Eq(screenshot.dimensions));
  tests::CompareBitmapToBitmap(CropSuggestionWindow(screenshot, bounds, displaySize),
                               CropSuggestionWindow(reference, bounds, displaySize),
                               "css_source_completion_visible", tests::PixelmatchIdentityParams());

  ImGui::GetIO().AddKeyEvent(ImGuiKey_Escape, true);
  window.beginFrame();
  drawSource();
  window.endFrame();
  ImGui::GetIO().AddKeyEvent(ImGuiKey_Escape, false);
  window.beginFrame();
  drawSource();
  ASSERT_FALSE(source.isAutocompleteOpen());
  window.endFrame();
  EXPECT_THAT(source.getText(), testing::HasSubstr("fill: no"));
  WriteEditorScreenshot(screenshot, "css_source_coloring_completion.png");
}

TEST(EditorShellTest, SampledFillChangesSelectedStylesInOneUndoAndDefaultsNewText) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "Hidden editor window is unavailable on this host";
  }
  constexpr std::string_view kSource =
      R"(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64">
<rect id="first" x="2" y="2" width="20" height="20" fill="red"/>
<rect id="second" x="30" y="2" width="20" height="20" fill="blue"/>
</svg>)";
  EditorShell shell(window, OptionsWithSource(kSource));
  ASSERT_THAT(shell.valid(), testing::Eq(true));
  EditorApp& app = EditorShellTestAccess::App(shell);
  svg::SVGDocument& document = app.document().document();
  const auto first = document.querySelector("#first");
  const auto second = document.querySelector("#second");
  ASSERT_THAT(first, testing::Optional(testing::_));
  ASSERT_THAT(second, testing::Optional(testing::_));
  app.setSelection(std::vector<svg::SVGElement>{*first, *second});
  const std::string before(document.source());

  EditorShellTestAccess::ApplySampledColor(shell, /*stroke=*/false, css::RGBA(51, 102, 153, 128));
  EXPECT_THAT(app.activePaintStyle().fill, testing::Eq("#33669980"));
  EXPECT_THAT(app.selectedElements(), testing::SizeIs(2));
  EXPECT_THAT(std::string(*first->getAttribute("style")), testing::HasSubstr("fill: #33669980"));
  EXPECT_THAT(std::string(*second->getAttribute("style")), testing::HasSubstr("fill: #33669980"));
  ASSERT_THAT(app.undoTimeline().nextUndoLabel(), testing::Optional(testing::_));
  EXPECT_THAT(*app.undoTimeline().nextUndoLabel(), testing::Eq("Sample document color"));
  app.undo();
  app.flushFrame();
  EXPECT_THAT(std::string(document.source()), testing::Eq(before));
  ASSERT_THAT(app.selectedElements(), testing::SizeIs(2));
  EXPECT_THAT(std::string(app.selectedElements()[0].id()), testing::Eq("first"));
  EXPECT_THAT(std::string(app.selectedElements()[1].id()), testing::Eq("second"));
  app.redo();
  app.flushFrame();
  ASSERT_THAT(app.selectedElements(), testing::SizeIs(2));
  EXPECT_THAT(std::string(app.selectedElements()[0].id()), testing::Eq("first"));
  EXPECT_THAT(std::string(app.selectedElements()[1].id()), testing::Eq("second"));
}

TEST(EditorShellTest, StrokeTargetUpdatesAuthoringDefaultWithoutDocumentUndo) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "Hidden editor window is unavailable on this host";
  }
  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_THAT(shell.valid(), testing::Eq(true));
  const std::string before(shell.documentSourceForReadback().value_or(""));
  ASSERT_THAT(EditorShellTestAccess::ArmEyedropper(shell, /*stroke=*/true), testing::Eq(true));
  EXPECT_THAT(EditorShellTestAccess::EyedropperTargetsStroke(shell), testing::Eq(true));
  EditorShellTestAccess::ApplySampledColor(shell, /*stroke=*/true, css::RGBA(17, 34, 51, 255));
  EditorShellTestAccess::CancelEyedropper(shell, /*restorePreviousTool=*/true);
  EXPECT_THAT(EditorShellTestAccess::App(shell).activePaintStyle().stroke, testing::Eq("#112233"));
  EXPECT_THAT(shell.documentSourceForReadback(), testing::Optional(testing::Eq(before)));
  EXPECT_THAT(EditorShellTestAccess::App(shell).canUndo(), testing::Eq(false));
}

TEST(EditorShellTest, EyedropperSamplesDonnerTextAndShowsEdgeLoupe) {
  gui::EditorWindow window(TestWindowOptions({
      .title = "Eyedropper integration test",
      .initialWidth = 1600,
      .initialHeight = 900,
      .forceOffscreenRenderTarget = true,
      .enableFramebufferReadback = true,
  }));
  if (!window.valid()) {
    GTEST_SKIP() << "Hidden editor window is unavailable on this host";
  }
  constexpr std::string_view kTextSource =
      R"(<svg xmlns="http://www.w3.org/2000/svg" width="240" height="120">
<text id="donner" x="10" y="75" font-family="sans-serif" font-size="48"
 style="fill:#53c4f1">Donner</text></svg>)";
  EditorShell shell(window, OptionsWithSource(kTextSource));
  ASSERT_THAT(shell.valid(), testing::Eq(true));
  RunFrameWithMouse(window, shell, ImVec2(-1.0f, -1.0f), false);
  RunFrameWithMouse(window, shell, ImVec2(-1.0f, -1.0f), false);
  ASSERT_THAT(EditorShellTestAccess::ArmEyedropper(shell, /*stroke=*/false), testing::Eq(true));

  const DocumentPixelCapture* capture = WaitForDocumentPixelCapture(window, shell);
  ASSERT_NE(capture, nullptr) << "The composed worker readback never reached the live canvas.";

  const ViewportState& viewport = shell.viewportForReadback();
  const Vector2d textScreen = viewport.documentToScreen(Vector2d(18.0, 55.0));
  const std::optional<Vector2i> pixel =
      DocumentPixelIndexAtScreenPoint(viewport, capture->identity.rasterViewport, textScreen);
  ASSERT_THAT(pixel, testing::Optional(testing::_));
  const std::optional<css::RGBA> color = ReadDocumentPixel(capture->bitmap, *pixel);
  ASSERT_THAT(color, testing::Optional(testing::_));
  EXPECT_EQ(color->r, 0x53);
  EXPECT_EQ(color->g, 0xc4);
  EXPECT_EQ(color->b, 0xf1);
  EXPECT_GE(color->a, 240)
      << "The sampled glyph point should remain nearly opaque across GPU antialiasing variants";

  const Vector2d edgeScreen = viewport.documentToScreen(Vector2d(2.0, 2.0));
  const std::optional<Vector2i> edgePixel =
      DocumentPixelIndexAtScreenPoint(viewport, capture->identity.rasterViewport, edgeScreen);
  ASSERT_THAT(edgePixel, testing::Optional(testing::_));
  EXPECT_THAT(edgePixel->x, testing::Lt(5));
  EXPECT_THAT(edgePixel->y, testing::Lt(5));
  const svg::RendererBitmap screenshot = CaptureFrameWithMouse(
      window, shell, ImVec2(static_cast<float>(edgeScreen.x), static_cast<float>(edgeScreen.y)));
  WriteEditorScreenshot(screenshot, "eyedropper_loupe_document_edge.png");
  const ImVec2 textMouse(static_cast<float>(textScreen.x), static_cast<float>(textScreen.y));
  RunFrameWithMouse(window, shell, textMouse, false);
  RunFrameWithMouse(window, shell, textMouse, true);
  RunFrameWithMouse(window, shell, textMouse, false);
  EXPECT_THAT(EditorShellTestAccess::ActiveToolIsSelect(shell), testing::Eq(true));
  EXPECT_THAT(EditorShellTestAccess::App(shell).activePaintStyle().fill, testing::Eq("#53c4f1"));

  DriveGlobalShortcut(shell, {ImGuiKey_T});
  MouseModifiers modifiers;
  modifiers.doubleClick = true;
  shell.queueDocumentSpaceReplayInputForTesting(EditorShellDocumentReplayInput{
      .documentPoint = Vector2d(20.0, 108.0),
      .leftMouseDown = true,
      .leftMousePressed = true,
      .modifiers = modifiers,
  });
  RunShellFrame(window, shell);
  shell.queueDocumentSpaceReplayInputForTesting(EditorShellDocumentReplayInput{
      .documentPoint = Vector2d(20.0, 108.0),
      .leftMouseReleased = true,
  });
  RunShellFrame(window, shell);
  ImGui::GetIO().AddInputCharactersUTF8("SVG");
  RunShellFrame(window, shell);
  ASSERT_TRUE(tests::WaitForNoRenderInFlight(shell.renderWorkerForReplay()));
  RunShellFrame(window, shell);
  ASSERT_THAT(EditorShellTestAccess::App(shell).selectedElements(), testing::SizeIs(1));
  const svg::SVGElement& newText = EditorShellTestAccess::App(shell).selectedElements().front();
  EXPECT_THAT(newText.type(), testing::Eq(svg::ElementType::Text));
  EXPECT_THAT(std::string(newText.id()), testing::Ne("donner"));
  const std::string newTextContent =
      newText.withReadAccess([&newText](svg::DocumentReadAccess&, EntityHandle) {
        return std::string(newText.cast<svg::SVGTextElement>().textContent());
      });
  EXPECT_THAT(newTextContent, testing::Eq("SVG"));
  ASSERT_THAT(newText.getAttribute("style"), testing::Optional(testing::_));
  EXPECT_THAT(std::string(*newText.getAttribute("style")), testing::HasSubstr("fill: #53c4f1"));
  const std::optional<svg::SVGElement> originalDonner =
      EditorShellTestAccess::App(shell).document().document().querySelector("#donner");
  ASSERT_THAT(originalDonner, testing::Optional(testing::_));
  const std::string originalContent =
      originalDonner->withReadAccess([&originalDonner](svg::DocumentReadAccess&, EntityHandle) {
        return std::string(originalDonner->cast<svg::SVGTextElement>().textContent());
      });
  EXPECT_THAT(originalContent, testing::Eq("Donner"));
}

namespace {

/// Source with enough lines before and after a resource that a focus partition computed against
/// stale line numbers lands on unrelated markup.
std::string SourceFocusInsertionSvg() {
  std::string source =
      "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"240\" height=\"160\">\n"
      "<defs>\n";
  for (int i = 0; i < 6; ++i) {
    source += "<linearGradient id=\"gradient-" + std::to_string(i) + "\">\n";
    source += "<stop offset=\"0\" stop-color=\"red\"/>\n";
    source += "<stop offset=\"1\" stop-color=\"blue\"/>\n";
    source += "</linearGradient>\n";
  }
  source += "</defs>\n";
  for (int i = 0; i < 24; ++i) {
    source += "<rect id=\"filler-" + std::to_string(i) + "\" x=\"" + std::to_string(200 + i) +
              "\" y=\"150\" width=\"1\" height=\"1\"/>\n";
  }
  source += "</svg>\n";
  return source;
}

int LineAtOffset(std::string_view text, std::size_t offset) {
  return static_cast<int>(std::count(text.begin(), text.begin() + offset, '\n'));
}

/// Describe which source lines the active focus partition keeps visible.
std::string DescribeFocusLines(const TextEditor& source) {
  const std::string text = source.getText();
  std::string description;
  const int lineCount = LineAtOffset(text, text.size()) + 1;
  std::size_t lineStart = 0;
  for (int line = 0; line < lineCount; ++line) {
    const std::size_t lineEnd = std::min(text.find('\n', lineStart), text.size());
    description +=
        source.isPositionInsideFocusRange(Coordinates(line, 0)) ? "  shown " : " folded ";
    description += std::to_string(line) + ": " + text.substr(lineStart, lineEnd - lineStart);
    description += "\n";
    lineStart = lineEnd + 1;
  }
  return description;
}

/// Run frames until the render worker is idle and every queued writeback reached the source pane.
void SettleShellFrames(gui::EditorWindow& window, EditorShell& shell) {
  const tests::HangGuard guard;
  for (int attempt = 0; attempt < 6; ++attempt) {
    RunShellFrame(window, shell);
    ASSERT_TRUE(
        shell.renderWorkerForReplay().waitUntilNoRenderInFlightForTesting(guard.deadline()));
  }
  RunShellFrame(window, shell);
}

/// Expect the focused source view to show the whole selected element, and to fold unrelated
/// filler markup.
void ExpectFocusShowsSelectedElement(EditorShell& shell, std::string_view contentMarker,
                                     std::string_view closeTag) {
  EditorApp& app = EditorShellTestAccess::App(shell);
  const TextEditor& source = EditorShellTestAccess::Source(shell);
  const std::string text = source.getText();
  ASSERT_EQ(text, internal::CanonicalizeForTextEditor(app.document().document().source()))
      << "the source pane must mirror the document before focus is checked";
  ASSERT_TRUE(EditorShellTestAccess::SourceFocusMode(shell));
  ASSERT_TRUE(source.hasFocusPartition()) << DescribeFocusLines(source);

  const std::size_t markerOffset = text.find(contentMarker);
  ASSERT_NE(markerOffset, std::string::npos) << text;
  const std::size_t openOffset = text.rfind('<', markerOffset);
  ASSERT_NE(openOffset, std::string::npos);
  // INVARIANT: A selected node may still be self-closing; its source ends at the first closing
  // form.
  const std::size_t closeOffset =
      std::min(text.find(closeTag, markerOffset), text.find("/>", markerOffset));
  ASSERT_NE(closeOffset, std::string::npos) << text;
  const int openLine = LineAtOffset(text, openOffset);
  const int closeLine = LineAtOffset(text, closeOffset);
  for (int line = openLine; line <= closeLine; ++line) {
    EXPECT_TRUE(source.isPositionInsideFocusRange(Coordinates(line, 0)))
        << "selected element line " << line << " is folded away\n"
        << DescribeFocusLines(source);
  }

  const std::size_t fillerOffset = text.find("id=\"filler-12\"");
  ASSERT_NE(fillerOffset, std::string::npos);
  EXPECT_FALSE(source.isPositionInsideFocusRange(Coordinates(LineAtOffset(text, fillerOffset), 0)))
      << "unrelated markup should stay folded\n"
      << DescribeFocusLines(source);
}

}  // namespace

TEST(EditorShellTest, SourceFocusRevealsNewTextWhileCreatingAndTyping) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(SourceFocusInsertionSvg(), "focus-new-text.svg"));
  ASSERT_TRUE(shell.valid());
  ASSERT_TRUE(EditorShellTestAccess::SourceFocusMode(shell));
  SettleShellFrames(window, shell);

  DriveGlobalShortcut(shell, {ImGuiKey_T});
  ASSERT_TRUE(EditorShellTestAccess::ActiveToolIsText(shell));
  MouseModifiers doubleClick;
  doubleClick.doubleClick = true;
  shell.queueDocumentSpaceReplayInputForTesting(EditorShellDocumentReplayInput{
      .documentPoint = Vector2d(20.0, 60.0),
      .leftMouseDown = true,
      .leftMousePressed = true,
      .modifiers = doubleClick,
  });
  RunShellFrame(window, shell);
  shell.queueDocumentSpaceReplayInputForTesting(EditorShellDocumentReplayInput{
      .documentPoint = Vector2d(20.0, 60.0),
      .leftMouseReleased = true,
  });
  SettleShellFrames(window, shell);

  ASSERT_TRUE(EditorShellTestAccess::TextToolIsEditing(shell));
  ASSERT_THAT(EditorShellTestAccess::App(shell).selectedElements(), testing::SizeIs(1));
  EXPECT_EQ(EditorShellTestAccess::App(shell).selectedElements().front().type(),
            svg::ElementType::Text);
  {
    SCOPED_TRACE("after creating the text element");
    ExpectFocusShowsSelectedElement(shell, "x=\"20\" y=\"60\"", "</text>");
  }

  for (const char* typed : {"S", "V", "G"}) {
    ImGui::GetIO().AddInputCharactersUTF8(typed);
    SettleShellFrames(window, shell);
    SCOPED_TRACE(std::string("after typing ") + typed);
    ExpectFocusShowsSelectedElement(shell, "x=\"20\" y=\"60\"", "</text>");
  }
  EXPECT_NE(EditorShellTestAccess::Source(shell).getText().find("SVG</text>"), std::string::npos);
}

TEST(EditorShellTest, DisablingSourceFocusClearsPendingEditPartitionImmediately) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "Hidden editor window is unavailable on this host";
  }

  for (const bool flushBeforeDisable : {false, true}) {
    SCOPED_TRACE(flushBeforeDisable ? "writeback awaiting source pane" : "queued insertion");
    EditorShell shell(window, OptionsWithSource(kInitialSvg, "focus-disable.svg"));
    ASSERT_THAT(shell.valid(), testing::Eq(true));
    EditorApp& app = EditorShellTestAccess::App(shell);
    auto target = app.document().document().querySelector("#target");
    ASSERT_THAT(target, testing::Optional(testing::_));
    app.setSelection(*target);
    EditorShellTestAccess::SetSourceFocusMode(shell, true);
    TextEditor& source = EditorShellTestAccess::Source(shell);
    ASSERT_THAT(source.hasFocusPartition(), testing::Eq(true));

    svg::SVGDocument& document = app.document().document();
    svg::SVGRectElement inserted = svg::SVGRectElement::Create(document);
    inserted.setAttribute("id", "inserted");
    app.applyMutation(EditorCommand::InsertElementCommand(document.svgElement(), inserted));
    if (flushBeforeDisable) {
      ASSERT_THAT(app.flushFrame(), testing::Eq(true));
      ASSERT_THAT(app.document().hasUnmirroredSourceDeltas(), testing::Eq(true));
    } else {
      ASSERT_THAT(app.document().hasPendingMutations(), testing::Eq(true));
    }
    const std::string beforeText = source.getText();
    const auto beforeVersion = app.document().currentFrameVersion();
    const bool beforePending = app.document().hasPendingMutations();
    const bool beforeUnmirrored = app.document().hasUnmirroredSourceDeltas();

    EditorShellTestAccess::SetSourceFocusMode(shell, false);
    EXPECT_THAT(EditorShellTestAccess::SourceFocusMode(shell), testing::Eq(false));
    EXPECT_THAT(source.hasFocusPartition(), testing::Eq(false));
    EXPECT_THAT(source.getText(), testing::Eq(beforeText));
    EXPECT_THAT(app.document().currentFrameVersion(), testing::Eq(beforeVersion));
    EXPECT_THAT(app.document().hasPendingMutations(), testing::Eq(beforePending));
    EXPECT_THAT(app.document().hasUnmirroredSourceDeltas(), testing::Eq(beforeUnmirrored));
  }
}

TEST(EditorShellTest, SourceFocusWaitsForInsertedElementToReachSourcePane) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  // INVARIANT: Select the inserted element while source still lacks it. Cover both queued insertion
  // and finished mutation with deferred writeback.
  for (const bool flushBeforeHighlight : {false, true}) {
    SCOPED_TRACE(flushBeforeHighlight ? "flushed, writeback pending" : "insertion still queued");
    EditorShell shell(window, OptionsWithSource(SourceFocusInsertionSvg(), "focus-insert.svg"));
    ASSERT_TRUE(shell.valid());
    SettleShellFrames(window, shell);

    EditorApp& app = EditorShellTestAccess::App(shell);
    svg::SVGDocument& document = app.document().document();
    svg::SVGRectElement inserted = svg::SVGRectElement::Create(document);
    inserted.setAttribute("id", "inserted");
    inserted.setAttribute("width", "5");
    inserted.setAttribute("height", "5");
    app.applyMutation(EditorCommand::InsertElementCommand(document.svgElement(), inserted));
    app.setSelection(inserted);
    if (flushBeforeHighlight) {
      ASSERT_TRUE(app.flushFrame());
    }
    EditorShellTestAccess::HighlightSelectionSourceIfNeeded(shell);

    SettleShellFrames(window, shell);
    ExpectFocusShowsSelectedElement(shell, "id=\"inserted\"", "/>");
  }
}

TEST(EditorShellTest, SourceFocusRevealsNewPenPath) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(SourceFocusInsertionSvg(), "focus-pen.svg"));
  ASSERT_TRUE(shell.valid());
  SettleShellFrames(window, shell);

  DriveGlobalShortcut(shell, {ImGuiKey_P});
  ASSERT_TRUE(EditorShellTestAccess::ActiveToolIsPen(shell));
  for (const Vector2d& point : {Vector2d(20.0, 60.0), Vector2d(100.0, 60.0)}) {
    shell.queueDocumentSpaceReplayInputForTesting(EditorShellDocumentReplayInput{
        .documentPoint = point,
        .leftMouseDown = true,
        .leftMousePressed = true,
    });
    RunShellFrame(window, shell);
    shell.queueDocumentSpaceReplayInputForTesting(EditorShellDocumentReplayInput{
        .documentPoint = point,
        .leftMouseReleased = true,
    });
    SettleShellFrames(window, shell);
  }

  ASSERT_THAT(EditorShellTestAccess::App(shell).selectedElements(), testing::SizeIs(1));
  EXPECT_EQ(EditorShellTestAccess::App(shell).selectedElements().front().type(),
            svg::ElementType::Path);
  ExpectFocusShowsSelectedElement(shell, "<path", "/>");
}

TEST(EditorShellTest, SourceFocusRevealsPastedShape) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(SourceFocusInsertionSvg(), "focus-paste.svg"));
  ASSERT_TRUE(shell.valid());
  EditorShellTestAccess::UseInMemoryShapeClipboard(shell);
  SettleShellFrames(window, shell);

  EditorApp& app = EditorShellTestAccess::App(shell);
  std::optional<svg::SVGElement> source = app.document().document().querySelector("#filler-3");
  ASSERT_TRUE(source.has_value());
  app.setSelection(*source);
  SettleShellFrames(window, shell);
  EditorShellTestAccess::CopySelectedShapesToClipboard(shell);
  ASSERT_TRUE(EditorShellTestAccess::ShapeClipboardHasText(shell));

  EditorShellTestAccess::PasteShapesFromClipboard(shell, /*inFront=*/false);
  SettleShellFrames(window, shell);

  ASSERT_THAT(app.selectedElements(), testing::SizeIs(1));
  EXPECT_EQ(std::string(app.selectedElements().front().id()), "filler-3_pasted");
  ExpectFocusShowsSelectedElement(shell, "id=\"filler-3_pasted\"", "/>");
}

TEST(EditorShellTest, SourceFocusFollowsSelectedElementMovedByDocumentEdit) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  struct SourceMovingEdit {
    const char* name;
    std::function<void(EditorShell&)> apply;
  };
  const std::vector<SourceMovingEdit> edits = {
      {"Bring to Front shortcut",
       [](EditorShell& shell) {
         DriveGlobalShortcut(shell, {ImGuiKey_RightBracket}, /*ctrl=*/true, /*shift=*/true);
       }},
      {"Send Backward shortcut",
       [](EditorShell& shell) {
         DriveGlobalShortcut(shell, {ImGuiKey_LeftBracket}, /*ctrl=*/true);
       }},
      {"sibling above deleted",
       [](EditorShell& shell) {
         EditorApp& app = EditorShellTestAccess::App(shell);
         std::optional<svg::SVGElement> sibling =
             app.document().document().querySelector("#filler-1");
         ASSERT_THAT(sibling, testing::Optional(testing::_));
         app.applyMutation(EditorCommand::DeleteElementCommand(*sibling));
       }},
  };

  for (const SourceMovingEdit& edit : edits) {
    SCOPED_TRACE(edit.name);
    EditorShell shell(window, OptionsWithSource(SourceFocusInsertionSvg(), "focus-move.svg"));
    ASSERT_TRUE(shell.valid());
    SettleShellFrames(window, shell);

    EditorApp& app = EditorShellTestAccess::App(shell);
    std::optional<svg::SVGElement> target = app.document().document().querySelector("#filler-3");
    ASSERT_THAT(target, testing::Optional(testing::_));
    app.setSelection(*target);
    SettleShellFrames(window, shell);
    {
      SCOPED_TRACE("before the edit");
      ExpectFocusShowsSelectedElement(shell, "id=\"filler-3\"", "/>");
    }

    const std::string sourceBefore(app.document().document().source());
    edit.apply(shell);
    SettleShellFrames(window, shell);

    ASSERT_NE(std::string(app.document().document().source()), sourceBefore);
    ASSERT_THAT(app.selectedElements(), testing::ElementsAre(*target));
    ExpectFocusShowsSelectedElement(shell, "id=\"filler-3\"", "/>");
    EXPECT_THAT(
        EditorShellTestAccess::Source(shell).getSelectedText(),
        testing::AllOf(testing::StartsWith("<rect id=\"filler-3\""), testing::EndsWith("/>")))
        << "the source selection highlight should cover the moved element";
  }
}

TEST(EditorShellTest, SourceFocusFollowsZOrderAfterTypingThatChangedNothing) {
  gui::EditorWindow window = MakeHiddenWindow();
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(SourceFocusInsertionSvg(), "focus-retype.svg"));
  ASSERT_TRUE(shell.valid());
  SettleShellFrames(window, shell);

  // INVARIANT: A reported typed edit that leaves source unchanged must not consume the later
  // document edit's focus scroll.
  TextEditor& source = EditorShellTestAccess::Source(shell);
  const std::size_t retypedOffset = source.getText().find("<rect id=\"filler-1\"");
  ASSERT_NE(retypedOffset, std::string::npos);
  source.setSelection(source.getCoordinatesAtByteOffset(retypedOffset),
                      source.getCoordinatesAtByteOffset(retypedOffset + 1u));
  source.resetTextChanged();
  source.insertText("<");
  ASSERT_TRUE(source.isTextChanged());
  window.beginFrame();
  ImGuiIO& io = ImGui::GetIO();
  if (!io.Fonts->IsBuilt()) {
    io.Fonts->Build();
  }
  EditorShellTestAccess::RenderSourcePane(shell, /*paneOriginY=*/0.0f, /*paneHeight=*/180.0f,
                                          /*paneWidth=*/260.0f, io.Fonts->Fonts[0]);
  window.endFrame();
  SettleShellFrames(window, shell);

  EditorApp& app = EditorShellTestAccess::App(shell);
  std::optional<svg::SVGElement> target = app.document().document().querySelector("#filler-3");
  ASSERT_THAT(target, testing::Optional(testing::_));
  app.setSelection(*target);
  SettleShellFrames(window, shell);
  DriveGlobalShortcut(shell, {ImGuiKey_RightBracket}, /*ctrl=*/true, /*shift=*/true);
  SettleShellFrames(window, shell);

  ExpectFocusShowsSelectedElement(shell, "id=\"filler-3\"", "/>");
  EXPECT_THAT(source.getSelectedText(),
              testing::AllOf(testing::StartsWith("<rect id=\"filler-3\""), testing::EndsWith("/>")))
      << "the source selection highlight should follow the moved element";
}

namespace {

/// Synthesizes a persisted ImGui .ini dock layout saved before the animation mode header window
/// existed.
std::string BuildLegacyPreAnimationDockIni() {
  ImGuiContext* previous = ImGui::GetCurrentContext();
  ImGuiContext* tempContext = ImGui::CreateContext();
  ImGui::SetCurrentContext(tempContext);
  ImGuiIO& io = ImGui::GetIO();
  io.ConfigFlags |= ImGuiConfigFlags_DockingEnable;
  io.DisplaySize = ImVec2(1400.0f, 900.0f);
  io.DeltaTime = 1.0f / 60.0f;
  io.IniFilename = nullptr;
  io.Fonts->Build();

  const ImGuiID dockspaceId = EditorDockSpaceId();
  for (int frame = 0; frame < 2; ++frame) {
    ImGui::NewFrame();
    ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f));
    ImGui::SetNextWindowSize(io.DisplaySize);
    ImGui::Begin("##dock_host", nullptr,
                 ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoCollapse |
                     ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove |
                     ImGuiWindowFlags_NoBringToFrontOnFocus | ImGuiWindowFlags_NoNavFocus |
                     ImGuiWindowFlags_NoDocking);
    if (frame == 0) {
      EditorDockLayoutParams params;
      params.size = io.DisplaySize;
      params.includeCompositorDebug = false;
      BuildDefaultDockLayout(dockspaceId, params);
    }
    ImGui::DockSpace(dockspaceId, ImVec2(0.0f, 0.0f), EditorDockSpaceFlags(/*locked=*/true));
    ImGui::End();
    ImGui::Begin(kRenderPaneWindowName);
    ImGui::End();
    ImGui::Begin(kLayersWindowName);
    ImGui::End();
    ImGui::Begin(kInspectorWindowName);
    ImGui::End();
    ImGui::Render();
  }

  std::size_t iniSize = 0;
  const char* savedIni = ImGui::SaveIniSettingsToMemory(&iniSize);
  const std::string iniText = savedIni != nullptr ? std::string(savedIni, iniSize) : std::string();
  ImGui::DestroyContext(tempContext);
  ImGui::SetCurrentContext(previous);
  return iniText;
}

/// Synthesizes a persisted .ini layout where the docked animation mode header is narrower than its
/// horizontal window padding (11.2px < 16px) so GetContentRegionAvail().x is non-positive.
std::string BuildZeroContentWidthAnimationModeIni() {
  ImGuiContext* previous = ImGui::GetCurrentContext();
  ImGuiContext* tempContext = ImGui::CreateContext();
  ImGui::SetCurrentContext(tempContext);
  ImGuiIO& io = ImGui::GetIO();
  io.ConfigFlags |= ImGuiConfigFlags_DockingEnable;
  io.DisplaySize = ImVec2(1400.0f, 900.0f);
  io.DeltaTime = 1.0f / 60.0f;
  io.IniFilename = nullptr;
  io.Fonts->Build();

  const ImGuiID dockspaceId = EditorDockSpaceId();
  for (int frame = 0; frame < 3; ++frame) {
    ImGui::NewFrame();
    ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f));
    ImGui::SetNextWindowSize(io.DisplaySize);
    ImGui::Begin("##dock_host", nullptr,
                 ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoCollapse |
                     ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove |
                     ImGuiWindowFlags_NoBringToFrontOnFocus | ImGuiWindowFlags_NoNavFocus |
                     ImGuiWindowFlags_NoDocking);
    if (frame == 0) {
      EditorDockLayoutParams params;
      params.size = io.DisplaySize;
      params.rightColumnRatio = 0.008f;
      params.includeCompositorDebug = false;
      BuildDefaultDockLayout(dockspaceId, params);
    }
    EnsureAnimationModeDock(dockspaceId, 40.0f);
    ImGui::DockSpace(dockspaceId, ImVec2(0.0f, 0.0f), EditorDockSpaceFlags(/*locked=*/true));
    ImGui::End();
    ImGui::Begin(kRenderPaneWindowName);
    ImGui::End();
    ImGui::Begin(kAnimationModeWindowName);
    ImGui::End();
    ImGui::Begin(kLayersWindowName);
    ImGui::End();
    ImGui::Begin(kInspectorWindowName);
    ImGui::End();
    ImGui::Render();
  }

  std::size_t iniSize = 0;
  const char* savedIni = ImGui::SaveIniSettingsToMemory(&iniSize);
  const std::string iniText = savedIni != nullptr ? std::string(savedIni, iniSize) : std::string();
  ImGui::DestroyContext(tempContext);
  ImGui::SetCurrentContext(previous);
  return iniText;
}

}  // namespace

TEST(EditorShellTest, PersistedPreAnimationDockIniDoesNotCrashOnFirstFrame) {
  const std::filesystem::path iniPath = TempPathForTest("legacy_dock.ini");
  WriteTextFile(iniPath, BuildLegacyPreAnimationDockIni());

  gui::EditorWindow window(TestWindowOptions({
      .title = "Donner EditorShell legacy ini test",
      .initialWidth = 1400,
      .initialHeight = 900,
      .imguiIniPath = iniPath.string(),
  }));
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_TRUE(shell.valid());
  for (int frame = 0; frame < 3; ++frame) {
    RunShellFrame(window, shell);
    EXPECT_TRUE(shell.valid());
    EXPECT_GT(EditorShellTestAccess::AnimationControlRect(shell).width(), 0.0);
  }
}

TEST(EditorShellTest, ZeroContentWidthAnimationModePanelSkipsSegmentsWithoutCrashing) {
  const std::filesystem::path iniPath = TempPathForTest("narrow_mode_panel.ini");
  WriteTextFile(iniPath, BuildZeroContentWidthAnimationModeIni());

  gui::EditorWindow window(TestWindowOptions({
      .title = "Donner EditorShell narrow mode panel test",
      .initialWidth = 1400,
      .initialHeight = 900,
      .imguiIniPath = iniPath.string(),
  }));
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_TRUE(shell.valid());
  RunShellFrame(window, shell);
  EXPECT_TRUE(shell.valid());
  EXPECT_DOUBLE_EQ(EditorShellTestAccess::AnimationControlRect(shell).width(), 0.0);
}

TEST(EditorShellTest, InteractionIdleStatsStayBusyWhileWorkerHasUnpolledResult) {
  gui::EditorWindow window(TestWindowOptions({
      .title = "Donner EditorShell unpolled worker idle stats test",
      .initialWidth = 1280,
      .initialHeight = 900,
  }));
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_THAT(shell.valid(), testing::IsTrue());
  for (int frame = 0; frame < 4; ++frame) {
    RunShellFrame(window, shell);
  }
  auto& coordinator = EditorShellTestAccess::Coordinator(shell);
  ASSERT_THAT(tests::WaitForNoRenderInFlight(coordinator.renderWorker()), testing::IsTrue());
  (void)coordinator.renderWorker().pollResult();
  ASSERT_THAT(EditorShellTestAccess::InteractionWorkerBusyForStats(shell), testing::IsFalse());

  auto& app = EditorShellTestAccess::App(shell);
  RenderRequest request(coordinator.renderer(), app.document().document());
  request.version = app.document().currentFrameVersion();
  request.documentGeneration = app.document().documentGeneration();
  request.rasterViewport.outputSizePx = Vector2i(128, 128);
  coordinator.renderWorker().requestRender(request);
  ASSERT_THAT(tests::WaitForNoRenderInFlight(coordinator.renderWorker()), testing::IsTrue());

  ASSERT_THAT(coordinator.renderWorker().hasUnpolledResult(), testing::IsTrue());
  EXPECT_THAT(EditorShellTestAccess::InteractionWorkerBusyForStats(shell), testing::IsTrue());

  ASSERT_THAT(coordinator.renderWorker().pollResult(), testing::Optional(testing::_));
  EXPECT_THAT(EditorShellTestAccess::InteractionWorkerBusyForStats(shell), testing::IsFalse());
}

TEST(EditorShellTest, InteractionIdleStatsReportPendingWorkForMutationsAndSettle) {
  gui::EditorWindow window(TestWindowOptions({
      .title = "Donner EditorShell pending render idle stats test",
      .initialWidth = 1280,
      .initialHeight = 900,
  }));
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_THAT(shell.valid(), testing::IsTrue());
  ASSERT_THAT(OpenAndLatchInitialView(window, shell), testing::IsTrue());
  RunIdleFramesToQuiescence(window, shell, 2);
  auto& coordinator = EditorShellTestAccess::Coordinator(shell);
  auto& app = EditorShellTestAccess::App(shell);
  EditorShellTestAccess::ClearRequestRenderAtEndOfFrame(shell);
  RunShellFrame(window, shell);
  ASSERT_THAT(EditorShellTestAccess::ViewportInitialized(shell), testing::IsTrue());
  ASSERT_THAT(app.document().hasPendingMutations(), testing::IsFalse());
  ASSERT_THAT(coordinator.presentationRefreshPending(), testing::IsFalse());
  ASSERT_THAT(coordinator.compositedPresentation().isWaitingForFullRender(), testing::IsFalse());
  EXPECT_THAT(EditorShellTestAccess::HasPendingRenderWorkForIdleStats(shell), testing::IsFalse());

  auto rect = app.document().document().querySelector("#target");
  ASSERT_THAT(rect, testing::Optional(testing::_));
  app.applyMutation(EditorCommand::SetTransformCommand(*rect, Transform2d::Translate(10.0, 5.0)));
  EXPECT_THAT(EditorShellTestAccess::HasPendingRenderWorkForIdleStats(shell), testing::IsTrue());
  EXPECT_THAT(shell.nextIdleWakeSeconds(), testing::Optional(testing::Eq(0.0f)));
  ASSERT_THAT(app.flushFrame(), testing::IsTrue());

  SelectTool::ActiveDragPreview settlePreview;
  settlePreview.entity = rect->entity();
  settlePreview.translation = Vector2d(10.0, 5.0);
  settlePreview.documentFromCachedDocument = Transform2d::Translate(10.0, 5.0);
  settlePreview.dragGeneration = 1;
  coordinator.compositedPresentation().beginSettling(settlePreview,
                                                     app.document().currentFrameVersion() + 1);
  EXPECT_THAT(EditorShellTestAccess::HasPendingRenderWorkForIdleStats(shell), testing::IsTrue());

  RunShellFrame(window, shell);
  EXPECT_THAT(EditorShellTestAccess::HasPendingRenderWorkForIdleStats(shell), testing::IsFalse());

  coordinator.compositedPresentation().beginSettling(std::nullopt, 0);
  RunShellFrame(window, shell);
  coordinator.requestPresentationRefresh();
  EXPECT_THAT(EditorShellTestAccess::HasPendingRenderWorkForIdleStats(shell), testing::IsTrue());

  RunIdleFramesToQuiescence(window, shell, 2);
  EXPECT_THAT(EditorShellTestAccess::HasPendingRenderWorkForIdleStats(shell), testing::IsFalse());
}

TEST(EditorShellTest, NextKeyRepeatWakeSecondsTracksHeldKeysAndIgnoresLoneModifiers) {
  gui::EditorWindow window(TestWindowOptions({
      .title = "Donner EditorShell key repeat wake test",
      .initialWidth = 800,
      .initialHeight = 600,
  }));
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kInitialSvg));
  ASSERT_TRUE(shell.valid());
  RunShellFrame(window, shell);

  ImGuiIO& io = ImGui::GetIO();
  io.KeyRepeatDelay = 0.275f;
  io.KeyRepeatRate = 0.05f;
  io.AddFocusEvent(true);
  EXPECT_THAT(shell.nextKeyRepeatWakeSeconds(), testing::Eq(std::nullopt));

  io.AddKeyEvent(ImGuiKey_LeftCtrl, true);
  RunShellFrame(window, shell);
  EXPECT_THAT(shell.nextKeyRepeatWakeSeconds(), testing::Eq(std::nullopt));

  io.AddKeyEvent(ImGuiKey_V, true);
  RunShellFrame(window, shell);
  const std::optional<float> initialWake = shell.nextKeyRepeatWakeSeconds();
  EXPECT_THAT(initialWake, testing::Optional(testing::FloatNear(0.276f, 0.01f)));
  ASSERT_TRUE(initialWake.has_value());
  EXPECT_THAT(shell.nextIdleWakeSeconds(), testing::Optional(testing::Le(*initialWake + 1e-4f)));

  io.KeysData[ImGuiKey_V - ImGuiKey_KeysData_OFFSET].DownDuration = 0.29f;
  EXPECT_THAT(shell.nextKeyRepeatWakeSeconds(),
              testing::Optional(testing::FloatNear(0.036f, 0.005f)));

  io.AddKeyEvent(ImGuiKey_V, false);
  io.AddKeyEvent(ImGuiKey_LeftCtrl, false);
  RunShellFrame(window, shell);
  EXPECT_THAT(shell.nextKeyRepeatWakeSeconds(), testing::Eq(std::nullopt));
}

namespace {

void WriteMotionScreenshotIfRequested(const svg::RendererBitmap& bitmap,
                                      std::string_view filename) {
  if (bitmap.empty()) {
    return;
  }
  if (const char* dir = std::getenv("TEST_UNDECLARED_OUTPUTS_DIR")) {
    const auto path = std::filesystem::path(dir) / filename;
    (void)svg::RendererImageIO::writeRgbaPixelsToPngFile(path.string().c_str(), bitmap.pixels,
                                                         bitmap.dimensions.x, bitmap.dimensions.y,
                                                         bitmap.rowBytes / 4u);
  }
}

void ClickScreenPoint(gui::EditorWindow& window, EditorShell& shell, ImVec2 point) {
  ImGuiIO& io = ImGui::GetIO();
  io.AddMousePosEvent(point.x, point.y);
  RunShellFrame(window, shell);
  io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
  RunShellFrame(window, shell);
  io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
  RunIdleFramesToQuiescence(window, shell, 4);
}

void DragStageDocumentPoints(gui::EditorWindow& window, EditorShell& shell, Vector2d startDoc,
                             Vector2d endDoc) {
  const auto& viewport = shell.viewportForReadback();
  const Vector2d startScreen = viewport.documentToScreen(startDoc);
  const Vector2d endScreen = viewport.documentToScreen(endDoc);
  ImGuiIO& io = ImGui::GetIO();
  io.AddMousePosEvent(static_cast<float>(startScreen.x), static_cast<float>(startScreen.y));
  RunShellFrame(window, shell);
  io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
  RunShellFrame(window, shell);
  for (int step = 1; step <= 4; ++step) {
    const double t = static_cast<double>(step) / 4.0;
    const Vector2d pos = startScreen + (endScreen - startScreen) * t;
    io.AddMousePosEvent(static_cast<float>(pos.x), static_cast<float>(pos.y));
    RunShellFrame(window, shell);
  }
  io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
  RunIdleFramesToQuiescence(window, shell, 6);
}

constexpr std::string_view kTwoKeyArtworkSvg =
    R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="240" height="140" viewBox="0 0 240 140"><rect width="240" height="140" fill="#ffffff"/><g id="badge" transform="translate(24 32)"><rect width="40" height="40" fill="#1d6fd8"/></g></svg>)svg";

}  // namespace

TEST(EditorShellTest, WindowMenuTogglesTimelineAndPreservesNormalSelection) {
  gui::EditorWindow window(TestWindowOptions({
      .title = "Donner EditorShell timeline toggle test",
      .initialWidth = 1280,
      .initialHeight = 800,
  }));
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  EditorShell shell(window, OptionsWithSource(kTwoKeyArtworkSvg, "timeline-toggle.svg"));
  ASSERT_THAT(shell.valid(), testing::IsTrue());
  RunIdleFramesToQuiescence(window, shell, 4);

  EXPECT_THAT(EditorShellTestAccess::MotionTimelineOpen(shell), testing::IsFalse());
  EditorShellTestAccess::ToggleMotionTimeline(shell);
  RunIdleFramesToQuiescence(window, shell, 4);
  EXPECT_THAT(EditorShellTestAccess::MotionTimelineOpen(shell), testing::IsTrue());
  EXPECT_THAT(EditorShellTestAccess::PosingMotionTarget(shell), testing::IsFalse());

  auto badge = EditorShellTestAccess::App(shell).document().document().querySelector("#badge");
  ASSERT_THAT(badge, testing::Ne(std::nullopt));
  EditorShellTestAccess::App(shell).setSelection(*badge);
  RunIdleFramesToQuiescence(window, shell, 4);
  EXPECT_THAT(EditorShellTestAccess::App(shell).selectedElement(), testing::Optional(*badge));

  const Box2d actionRect = EditorShellTestAccess::MotionActionRect(shell);
  ASSERT_THAT(actionRect.width(), testing::Gt(0.0));
  ClickScreenPoint(
      window, shell,
      ImVec2(static_cast<float>((actionRect.topLeft.x + actionRect.bottomRight.x) * 0.5),
             static_cast<float>((actionRect.topLeft.y + actionRect.bottomRight.y) * 0.5)));
  EXPECT_THAT(EditorShellTestAccess::PosingMotionTarget(shell), testing::IsTrue());

  EditorShellTestAccess::ToggleMotionTimeline(shell);
  RunIdleFramesToQuiescence(window, shell, 4);
  EXPECT_THAT(EditorShellTestAccess::MotionTimelineOpen(shell), testing::IsFalse());
  EXPECT_THAT(EditorShellTestAccess::PosingMotionTarget(shell), testing::IsFalse());
}

TEST(EditorShellTest, TwoKeyPositionWorkflowScrubsPlaysUndoesSavesAndReopens) {
  gui::EditorWindow window(TestWindowOptions({
      .title = "Donner EditorShell two-key position workflow",
      .initialWidth = 1280,
      .initialHeight = 800,
      .enableFramebufferReadback = true,
  }));
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  std::string savedSvg;
  {
    auto options = OptionsWithSource(kTwoKeyArtworkSvg, "two-key-badge.svg");
    options.showTimeline = true;
    EditorShell shell(window, std::move(options));
    ASSERT_THAT(shell.valid(), testing::IsTrue());
    RunIdleFramesToQuiescence(window, shell, 6);

    auto badge = EditorShellTestAccess::App(shell).document().document().querySelector("#badge");
    ASSERT_THAT(badge, testing::Ne(std::nullopt));
    EditorShellTestAccess::App(shell).setSelection(*badge);
    RunIdleFramesToQuiescence(window, shell, 4);

    const Box2d actionRect = EditorShellTestAccess::MotionActionRect(shell);
    ASSERT_THAT(actionRect.width(), testing::Gt(0.0));
    ClickScreenPoint(
        window, shell,
        ImVec2(static_cast<float>((actionRect.topLeft.x + actionRect.bottomRight.x) * 0.5),
               static_cast<float>((actionRect.topLeft.y + actionRect.bottomRight.y) * 0.5)));
    ASSERT_THAT(EditorShellTestAccess::PosingMotionTarget(shell), testing::IsTrue());

    EditorShellTestAccess::SeekMotionFrame(shell, 48);
    RunIdleFramesToQuiescence(window, shell, 4);
    EditorShellTestAccess::SetMotionRecording(shell, true);

    const auto& handlesAtEnd = EditorShellTestAccess::StageHandles(shell);
    ASSERT_THAT(handlesAtEnd, testing::SizeIs(1u));
    ASSERT_THAT(handlesAtEnd.front().bounds, testing::Ne(std::nullopt));
    const Vector2d startCenter =
        (handlesAtEnd.front().bounds->topLeft + handlesAtEnd.front().bounds->bottomRight) * 0.5;
    DragStageDocumentPoints(window, shell, startCenter, startCenter + Vector2d(80.0, 20.0));
    WriteMotionScreenshotIfRequested(CaptureShellFrame(window, shell),
                                     "timeline-two-key-authoring.png");

    const auto track = badge->querySelector("animateTransform");
    ASSERT_THAT(track, testing::Ne(std::nullopt));
    EXPECT_THAT(track->getAttribute("data-donner-motion"),
                testing::Optional(testing::Eq(RcString("position"))));
    EXPECT_THAT(track->getAttribute("fill"), testing::Optional(testing::Eq(RcString("freeze"))));
    EXPECT_THAT(track->getAttribute("additive"), testing::Optional(testing::Eq(RcString("sum"))));
    EXPECT_THAT(track->getAttribute("keyTimes"), testing::Optional(testing::Eq(RcString("0;1"))));

    // INVARIANT: The midpoint applies half the recorded offset to the authored translation,
    // so the expected position is the base (24, 32) plus (40, 10).
    EditorShellTestAccess::SeekMotionFrame(shell, 24);
    RunIdleFramesToQuiescence(window, shell, 6);
    WriteMotionScreenshotIfRequested(CaptureShellFrame(window, shell),
                                     "timeline-scrub-inbetween.png");
    const auto& midHandles = EditorShellTestAccess::StageHandles(shell);
    ASSERT_THAT(midHandles, testing::SizeIs(1u));
    EXPECT_THAT(midHandles.front().capturedDocumentFromElement.translation().x,
                testing::DoubleNear(64.0, 2.0));
    EXPECT_THAT(midHandles.front().capturedDocumentFromElement.translation().y,
                testing::DoubleNear(42.0, 2.0));

    EditorShellTestAccess::SeekMotionFrame(shell, 0);
    RunIdleFramesToQuiescence(window, shell, 4);
    EditorShellTestAccess::ToggleMotionPlayback(shell);
    RunIdleFramesToQuiescence(window, shell, 4);
    EditorShellTestAccess::ToggleMotionPlayback(shell);
    RunIdleFramesToQuiescence(window, shell, 4);

    EditorShellTestAccess::SeekMotionFrame(shell, 48);
    RunIdleFramesToQuiescence(window, shell, 6);
    const auto& endHandles = EditorShellTestAccess::StageHandles(shell);
    ASSERT_THAT(endHandles, testing::SizeIs(1u));
    ASSERT_THAT(endHandles.front().bounds, testing::Ne(std::nullopt));
    const Vector2d endCenter =
        (endHandles.front().bounds->topLeft + endHandles.front().bounds->bottomRight) * 0.5;
    DragStageDocumentPoints(window, shell, endCenter, endCenter + Vector2d(0.0, 20.0));
    const auto& modifiedHandles = EditorShellTestAccess::StageHandles(shell);
    ASSERT_THAT(modifiedHandles, testing::SizeIs(1u));
    EXPECT_THAT(modifiedHandles.front().capturedDocumentFromElement.translation().y,
                testing::DoubleNear(72.0, 2.0));

    EditorShellTestAccess::RequestUndo(shell);
    RunIdleFramesToQuiescence(window, shell, 6);
    EditorShellTestAccess::SeekMotionFrame(shell, 48);
    RunIdleFramesToQuiescence(window, shell, 6);
    ASSERT_THAT(EditorShellTestAccess::PosingMotionTarget(shell), testing::IsTrue());
    const auto& undoneHandles = EditorShellTestAccess::StageHandles(shell);
    ASSERT_THAT(undoneHandles, testing::SizeIs(1u));
    EXPECT_THAT(undoneHandles.front().capturedDocumentFromElement.translation().y,
                testing::DoubleNear(52.0, 2.0));

    EditorShellTestAccess::RequestRedo(shell);
    RunIdleFramesToQuiescence(window, shell, 6);
    EditorShellTestAccess::SeekMotionFrame(shell, 48);
    RunIdleFramesToQuiescence(window, shell, 6);
    ASSERT_THAT(EditorShellTestAccess::PosingMotionTarget(shell), testing::IsTrue());
    const auto& redoneHandles = EditorShellTestAccess::StageHandles(shell);
    ASSERT_THAT(redoneHandles, testing::SizeIs(1u));
    EXPECT_THAT(redoneHandles.front().capturedDocumentFromElement.translation().y,
                testing::DoubleNear(72.0, 2.0));

    savedSvg = std::string(EditorShellTestAccess::App(shell).document().document().source());
    EXPECT_THAT(savedSvg, testing::HasSubstr("transform=\"translate(24 32)\""));
    EXPECT_THAT(savedSvg, testing::HasSubstr("<animateTransform"));
    EXPECT_THAT(savedSvg, testing::HasSubstr("data-donner-motion=\"position\""));
  }

  auto reopenOptions = OptionsWithSource(savedSvg, "two-key-badge-reopened.svg");
  reopenOptions.showTimeline = true;
  EditorShell reopened(window, std::move(reopenOptions));
  ASSERT_THAT(reopened.valid(), testing::IsTrue());
  RunIdleFramesToQuiescence(window, reopened, 6);

  auto reopenedBadge =
      EditorShellTestAccess::App(reopened).document().document().querySelector("#badge");
  ASSERT_THAT(reopenedBadge, testing::Ne(std::nullopt));
  EditorShellTestAccess::App(reopened).setSelection(*reopenedBadge);
  RunIdleFramesToQuiescence(window, reopened, 4);
  const Box2d reopenedAction = EditorShellTestAccess::MotionActionRect(reopened);
  ASSERT_THAT(reopenedAction.width(), testing::Gt(0.0));
  ClickScreenPoint(
      window, reopened,
      ImVec2(static_cast<float>((reopenedAction.topLeft.x + reopenedAction.bottomRight.x) * 0.5),
             static_cast<float>((reopenedAction.topLeft.y + reopenedAction.bottomRight.y) * 0.5)));

  EditorShellTestAccess::SeekMotionFrame(reopened, 24);
  RunIdleFramesToQuiescence(window, reopened, 6);
  WriteMotionScreenshotIfRequested(CaptureShellFrame(window, reopened), "timeline-reopened.png");
  const auto& reopenedMidHandles = EditorShellTestAccess::StageHandles(reopened);
  ASSERT_THAT(reopenedMidHandles, testing::SizeIs(1u));
  EXPECT_THAT(reopenedMidHandles.front().capturedDocumentFromElement.translation().x,
              testing::DoubleNear(64.0, 2.0));
  EXPECT_THAT(reopenedMidHandles.front().capturedDocumentFromElement.translation().y,
              testing::DoubleNear(52.0, 2.0));

  EditorShellTestAccess::SetAnimationPreview(reopened, true);
  RunIdleFramesToQuiescence(window, reopened, 4);
  EditorShellTestAccess::SetAnimationPreview(reopened, false);
  RunIdleFramesToQuiescence(window, reopened, 4);
  EXPECT_THAT(EditorShellTestAccess::MotionTimelineOpen(reopened), testing::IsTrue());
}

TEST(EditorShellTest, SkeletalIkChainDragsWristCommitsKeysUndoesSavesAndReopens) {
  gui::EditorWindow window(TestWindowOptions({
      .title = "Donner EditorShell skeletal IK workflow",
      .initialWidth = 1280,
      .initialHeight = 800,
      .enableFramebufferReadback = true,
  }));
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  constexpr std::string_view kTwoBoneRigSvg = R"svg(
<svg xmlns="http://www.w3.org/2000/svg" width="240" height="180" viewBox="0 0 240 180">
  <rect width="240" height="180" fill="#eef3f7"/>
  <rect x="60" y="60" width="36" height="72" rx="8" fill="#22a559"/>
  <g transform="translate(96 80)">
    <g id="Shoulder" data-donner-bone-end="44 8">
      <animateTransform data-donner-motion="rotation" attributeName="transform" type="rotate"
                        additive="sum" dur="2s" calcMode="spline" fill="freeze"
                        values="0;0" keyTimes="0;1" keySplines="0.333333 0 0.666667 1"/>
      <g transform="translate(-96 -80)">
        <rect x="92" y="74" width="52" height="16" rx="6" fill="#f0c8a0"/>
        <g transform="translate(140 88)">
          <g id="Elbow" data-donner-bone-end="36 -16" data-donner-ik-bend="positive">
            <animateTransform data-donner-motion="rotation" attributeName="transform" type="rotate"
                              additive="sum" dur="2s" calcMode="spline" fill="freeze"
                              values="0;0" keyTimes="0;1" keySplines="0.333333 0 0.666667 1"/>
            <g transform="translate(-140 -88)">
              <rect x="136" y="72" width="44" height="14" rx="6" fill="#e2b488"/>
              <circle cx="176" cy="72" r="9" fill="#3b82f6"/>
            </g>
          </g>
        </g>
      </g>
    </g>
  </g>
</svg>)svg";

  std::string savedSvg;
  {
    auto options = OptionsWithSource(kTwoBoneRigSvg, "two-bone-ik.svg");
    options.showTimeline = true;
    EditorShell shell(window, std::move(options));
    ASSERT_THAT(shell.valid(), testing::IsTrue());
    RunIdleFramesToQuiescence(window, shell, 6);

    auto elbow = EditorShellTestAccess::App(shell).document().document().querySelector("#Elbow");
    ASSERT_THAT(elbow, testing::Ne(std::nullopt));
    EditorShellTestAccess::App(shell).setSelection(*elbow);
    RunIdleFramesToQuiescence(window, shell, 4);

    const Box2d actionRect = EditorShellTestAccess::MotionActionRect(shell);
    ASSERT_THAT(actionRect.width(), testing::Gt(0.0));
    ClickScreenPoint(
        window, shell,
        ImVec2(static_cast<float>((actionRect.topLeft.x + actionRect.bottomRight.x) * 0.5),
               static_cast<float>((actionRect.topLeft.y + actionRect.bottomRight.y) * 0.5)));
    ASSERT_THAT(EditorShellTestAccess::PosingMotionTarget(shell), testing::IsTrue());
    EditorShellTestAccess::SetMotionRecording(shell, true);

    EditorShellTestAccess::SeekMotionFrame(shell, 24);
    RunIdleFramesToQuiescence(window, shell, 6);

    const auto& handles = EditorShellTestAccess::StageHandles(shell);
    ASSERT_THAT(handles, testing::SizeIs(2u));
    const auto elbowHandle = std::find_if(handles.begin(), handles.end(),
                                          [&](const auto& h) { return h.target.id() == "Elbow"; });
    ASSERT_THAT(elbowHandle, testing::Ne(handles.end()));

    const Vector2d startTip = elbowHandle->tip;
    const Vector2d targetGoal(154.0, 44.0);
    DragStageDocumentPoints(window, shell, startTip, targetGoal);
    RunIdleFramesToQuiescence(window, shell, 6);
    WriteMotionScreenshotIfRequested(CaptureShellFrame(window, shell), "skeleton-ik-posed.png");

    const auto& posedHandles = EditorShellTestAccess::StageHandles(shell);
    const auto posedElbow = std::find_if(posedHandles.begin(), posedHandles.end(),
                                         [&](const auto& h) { return h.target.id() == "Elbow"; });
    ASSERT_THAT(posedElbow, testing::Ne(posedHandles.end()));
    EXPECT_THAT(posedElbow->tip.x, testing::DoubleNear(targetGoal.x, 3.0));
    EXPECT_THAT(posedElbow->tip.y, testing::DoubleNear(targetGoal.y, 3.0));

    auto shoulderTrack = EditorShellTestAccess::App(shell).document().document().querySelector(
        "#Shoulder > animateTransform");
    auto elbowTrack = EditorShellTestAccess::App(shell).document().document().querySelector(
        "#Elbow > animateTransform");
    ASSERT_THAT(shoulderTrack, testing::Ne(std::nullopt));
    ASSERT_THAT(elbowTrack, testing::Ne(std::nullopt));
    EXPECT_THAT(shoulderTrack->getAttribute("keyTimes"),
                testing::Optional(testing::Eq(RcString("0;0.5;1"))));
    EXPECT_THAT(elbowTrack->getAttribute("keyTimes"),
                testing::Optional(testing::Eq(RcString("0;0.5;1"))));

    EditorShellTestAccess::RequestUndo(shell);
    RunIdleFramesToQuiescence(window, shell, 6);
    auto undoneElbowTrack = EditorShellTestAccess::App(shell).document().document().querySelector(
        "#Elbow > animateTransform");
    ASSERT_THAT(undoneElbowTrack, testing::Ne(std::nullopt));
    EXPECT_THAT(undoneElbowTrack->getAttribute("keyTimes"),
                testing::Optional(testing::Eq(RcString("0;1"))));

    EditorShellTestAccess::RequestRedo(shell);
    RunIdleFramesToQuiescence(window, shell, 6);
    savedSvg = std::string(EditorShellTestAccess::App(shell).document().document().source());
  }

  auto reopenOptions = OptionsWithSource(savedSvg, "two-bone-ik-reopened.svg");
  reopenOptions.showTimeline = true;
  EditorShell reopened(window, std::move(reopenOptions));
  ASSERT_THAT(reopened.valid(), testing::IsTrue());
  RunIdleFramesToQuiescence(window, reopened, 6);
  auto reopenedElbow =
      EditorShellTestAccess::App(reopened).document().document().querySelector("#Elbow");
  ASSERT_THAT(reopenedElbow, testing::Ne(std::nullopt));
  EditorShellTestAccess::App(reopened).setSelection(*reopenedElbow);
  RunIdleFramesToQuiescence(window, reopened, 4);
  const Box2d reopenedAction = EditorShellTestAccess::MotionActionRect(reopened);
  ASSERT_THAT(reopenedAction.width(), testing::Gt(0.0));
  ClickScreenPoint(
      window, reopened,
      ImVec2(static_cast<float>((reopenedAction.topLeft.x + reopenedAction.bottomRight.x) * 0.5),
             static_cast<float>((reopenedAction.topLeft.y + reopenedAction.bottomRight.y) * 0.5)));
  EditorShellTestAccess::SeekMotionFrame(reopened, 24);
  RunIdleFramesToQuiescence(window, reopened, 6);
  const auto& reopenedHandles = EditorShellTestAccess::StageHandles(reopened);
  const auto reopenedElbowHandle =
      std::find_if(reopenedHandles.begin(), reopenedHandles.end(),
                   [&](const auto& h) { return h.target.id() == "Elbow"; });
  ASSERT_THAT(reopenedElbowHandle, testing::Ne(reopenedHandles.end()));
  EXPECT_THAT(reopenedElbowHandle->tip.x, testing::DoubleNear(154.0, 3.0));
  EXPECT_THAT(reopenedElbowHandle->tip.y, testing::DoubleNear(44.0, 3.0));
}

/// A reference to a drawing in \ref DrawingCelListTest. The URL refers to a string literal.
struct DrawingCelListCase {
  std::string_view name;
  std::string_view url;
  std::vector<int> rowsFromEnd;  //!< Rows drawn as selected, counted from the last one.

  friend std::ostream& operator<<(std::ostream& os, const DrawingCelListCase& test) {
    return os << test.name;
  }
};

class DrawingCelListTest : public testing::TestWithParam<DrawingCelListCase> {};

TEST_P(DrawingCelListTest, SelectsTheReferencedDrawing) {
  gui::EditorWindow window(TestWindowOptions({
      .title = "Donner EditorShell drawing cel list",
      .initialWidth = 1280,
      .initialHeight = 800,
  }));
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  // The first drawing's id is too long to be referenced.
  const std::string source = R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="160" height="120">
    <defs><g id=")svg" + std::string(svg::Reference::kMaximumHrefBytes, 'x') +
                             R"svg("/><g id="cel"/><g id="a b"/><g id="A"/><g id="%41"/></defs>
    <use id="target" href="#cel"><animate data-donner-motion="drawing" attributeName="href"
      calcMode="discrete" dur="2s" fill="freeze" keyTimes="0;0.5" values=")svg" +
                             std::string(GetParam().url) + ";#cel\"/></use></svg>";
  auto options = OptionsWithSource(source, "cel-list.svg");
  options.showTimeline = true;
  EditorShell shell(window, std::move(options));
  ASSERT_THAT(shell.valid(), testing::IsTrue());
  // Opening the timeline in the first frame resets its target.
  RunIdleFramesToQuiescence(window, shell, 4);
  const auto use = EditorShellTestAccess::App(shell).document().document().querySelector("#target");
  ASSERT_THAT(use, testing::Ne(std::nullopt));
  EditorShellTestAccess::SelectMotionTarget(shell, *use);
  RunIdleFramesToQuiescence(window, shell, 2);

  ImGuiWindow* timeline = ImGui::FindWindowByName("Motion timeline");
  ASSERT_THAT(timeline, testing::NotNull());
  ImGui::ActivateItemByID(timeline->GetID("##drawing_cel"));
  RunIdleFramesToQuiescence(window, shell, 3);
  EXPECT_THAT(tests::SelectedPopupRowsFromEnd(), testing::ElementsAreArray(GetParam().rowsFromEnd));
}

INSTANTIATE_TEST_SUITE_P(References, DrawingCelListTest,
                         testing::Values(DrawingCelListCase{"Plain", "#cel", {3}},
                                         DrawingCelListCase{"Encoded", "#%63el", {3}},
                                         DrawingCelListCase{"PlainSpace", "#a b", {2}},
                                         DrawingCelListCase{"EncodedSpace", "#a%20b", {2}},
                                         DrawingCelListCase{"DecodesToAnotherId", "#%41", {1}},
                                         DrawingCelListCase{"IdWithAnEscape", "#%2541", {0}},
                                         DrawingCelListCase{"NamesNoId", "#%00", {}}),
                         [](const testing::TestParamInfo<DrawingCelListCase>& testInfo) {
                           return std::string(testInfo.param.name);
                         });

TEST(EditorShellTest, DrawingCelTrackSnapshotsAndSamplesDiscreteUseHref) {
  gui::EditorWindow window(TestWindowOptions({
      .title = "Donner EditorShell drawing cel track",
      .initialWidth = 1280,
      .initialHeight = 800,
  }));
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  constexpr std::string_view kCelSvg = R"svg(
<svg xmlns="http://www.w3.org/2000/svg" width="160" height="120" viewBox="0 0 160 120">
  <defs>
    <g id="cel-idle"><circle cx="80" cy="60" r="24" fill="#facc15"/></g>
    <g id="cel-attack"><rect x="52" y="36" width="56" height="48" rx="8" fill="#ef4444"/></g>
  </defs>
  <use id="character" href="#cel-idle">
    <animate data-donner-motion="drawing" attributeName="href" calcMode="discrete"
             dur="2s" fill="freeze" values="#cel-idle;#cel-attack;#cel-idle" keyTimes="0;0.25;0.75"/>
  </use>
</svg>)svg";

  auto options = OptionsWithSource(kCelSvg, "cel-track.svg");
  options.showTimeline = true;
  EditorShell shell(window, std::move(options));
  ASSERT_THAT(shell.valid(), testing::IsTrue());
  RunIdleFramesToQuiescence(window, shell, 4);

  auto character =
      EditorShellTestAccess::App(shell).document().document().querySelector("#character");
  ASSERT_THAT(character, testing::Ne(std::nullopt));
  const MotionLayer layer = SnapshotMotionLayer(*character);
  EXPECT_THAT(layer.isDrawing(), testing::IsTrue());
  ASSERT_THAT(layer.keys, testing::Ne(std::nullopt));
  EXPECT_THAT(SampleMotionPose(*layer.keys, 0).ref, testing::StrEq("#cel-idle"));
  EXPECT_THAT(SampleMotionPose(*layer.keys, 12).ref, testing::StrEq("#cel-attack"));
  EXPECT_THAT(SampleMotionPose(*layer.keys, 36).ref, testing::StrEq("#cel-idle"));
}

TEST(EditorShellTest, BoneToolRigsUnriggedSvgPosesWithIkSavesAndReopens) {
  gui::EditorWindow window(TestWindowOptions({
      .title = "Donner EditorShell bone tool rig new svg",
      .initialWidth = 1280,
      .initialHeight = 800,
      .enableFramebufferReadback = true,
  }));
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  constexpr std::string_view kUnriggedSvg = R"svg(
<svg xmlns="http://www.w3.org/2000/svg" width="240" height="200" viewBox="0 0 240 200">
  <rect id="bg" width="240" height="200" fill="#f1f5f9"/>
  <rect id="torso" x="56" y="76" width="38" height="72" rx="10" fill="#16a34a"/>
  <rect id="upper-arm" x="92" y="78" width="20" height="50" rx="10" fill="#f4b689"/>
  <rect id="forearm" x="93" y="132" width="18" height="48" rx="9" fill="#eab38f"/>
</svg>)svg";

  std::string savedSvg;
  {
    auto options = OptionsWithSource(kUnriggedSvg, "unrigged-character.svg");
    options.showTimeline = true;
    EditorShell shell(window, std::move(options));
    ASSERT_THAT(shell.valid(), testing::IsTrue());
    RunIdleFramesToQuiescence(window, shell, 6);

    ImGuiIO& io = ImGui::GetIO();
    io.AddKeyEvent(ImGuiKey_B, true);
    RunShellFrame(window, shell);
    io.AddKeyEvent(ImGuiKey_B, false);
    RunIdleFramesToQuiescence(window, shell, 4);
    EXPECT_THAT(EditorShellTestAccess::ActiveToolIsBone(shell), testing::IsTrue());
    EXPECT_THAT(EditorShellTestAccess::MotionTimelineOpen(shell), testing::IsTrue());
    EXPECT_THAT(EditorShellTestAccess::MotionFrame(shell), testing::Eq(0));

    DragStageDocumentPoints(window, shell, Vector2d(102.0, 86.0), Vector2d(102.0, 130.0));
    RunIdleFramesToQuiescence(window, shell, 6);
    ASSERT_THAT(EditorShellTestAccess::App(shell).document().document().querySelector("#Bone1"),
                testing::Ne(std::nullopt));

    DragStageDocumentPoints(window, shell, Vector2d(103.0, 131.0), Vector2d(102.0, 174.0));
    RunIdleFramesToQuiescence(window, shell, 6);
    ASSERT_THAT(
        EditorShellTestAccess::App(shell).document().document().querySelector("#Bone1 #Bone2"),
        testing::Ne(std::nullopt));
    ASSERT_THAT(
        EditorShellTestAccess::App(shell).document().document().querySelector("#Bone1 #upper-arm"),
        testing::Ne(std::nullopt));
    ASSERT_THAT(
        EditorShellTestAccess::App(shell).document().document().querySelector("#Bone2 #forearm"),
        testing::Ne(std::nullopt));
    ASSERT_THAT(EditorShellTestAccess::App(shell).document().document().querySelector("svg > #bg"),
                testing::Ne(std::nullopt));
    ASSERT_THAT(
        EditorShellTestAccess::App(shell).document().document().querySelector("svg > #torso"),
        testing::Ne(std::nullopt));

    io.AddKeyEvent(ImGuiKey_V, true);
    RunShellFrame(window, shell);
    io.AddKeyEvent(ImGuiKey_V, false);
    RunIdleFramesToQuiescence(window, shell, 4);
    EXPECT_THAT(EditorShellTestAccess::ActiveToolIsSelect(shell), testing::IsTrue());

    EditorShellTestAccess::SeekMotionFrame(shell, 24);
    EditorShellTestAccess::SetMotionRecording(shell, true);
    RunIdleFramesToQuiescence(window, shell, 6);

    const auto& initialHandles = EditorShellTestAccess::StageHandles(shell);
    const auto bone2Handle = std::find_if(initialHandles.begin(), initialHandles.end(),
                                          [&](const auto& h) { return h.target.id() == "Bone2"; });
    ASSERT_THAT(bone2Handle, testing::Ne(initialHandles.end()));
    const Vector2d wristStart = bone2Handle->tip;
    const Vector2d wristGoal(154.0, 126.0);
    DragStageDocumentPoints(window, shell, wristStart, wristGoal);
    RunIdleFramesToQuiescence(window, shell, 8);
    WriteMotionScreenshotIfRequested(CaptureShellFrame(window, shell),
                                     "bone-tool-rigged-new-svg.png");

    const auto& posedHandles = EditorShellTestAccess::StageHandles(shell);
    const auto posedBone2 = std::find_if(posedHandles.begin(), posedHandles.end(),
                                         [&](const auto& h) { return h.target.id() == "Bone2"; });
    ASSERT_THAT(posedBone2, testing::Ne(posedHandles.end()));
    EXPECT_THAT(posedBone2->tip.x, testing::DoubleNear(wristGoal.x, 3.0));
    EXPECT_THAT(posedBone2->tip.y, testing::DoubleNear(wristGoal.y, 3.0));

    auto bone1Track = EditorShellTestAccess::App(shell).document().document().querySelector(
        "#Bone1 > animateTransform");
    auto bone2Track = EditorShellTestAccess::App(shell).document().document().querySelector(
        "#Bone2 > animateTransform");
    ASSERT_THAT(bone1Track, testing::Ne(std::nullopt));
    ASSERT_THAT(bone2Track, testing::Ne(std::nullopt));
    EXPECT_THAT(bone1Track->getAttribute("keyTimes"),
                testing::Optional(testing::Eq(RcString("0;0.5;1"))));
    EXPECT_THAT(bone2Track->getAttribute("keyTimes"),
                testing::Optional(testing::Eq(RcString("0;0.5;1"))));

    EditorShellTestAccess::RequestUndo(shell);
    RunIdleFramesToQuiescence(window, shell, 6);
    EXPECT_THAT(EditorShellTestAccess::App(shell)
                    .document()
                    .document()
                    .querySelector("#Bone2 > animateTransform")
                    ->getAttribute("keyTimes"),
                testing::Optional(testing::Eq(RcString("0;1"))));
    EditorShellTestAccess::RequestUndo(shell);
    RunIdleFramesToQuiescence(window, shell, 6);
    EXPECT_THAT(EditorShellTestAccess::App(shell).document().document().querySelector("#Bone2"),
                testing::Eq(std::nullopt));
    EditorShellTestAccess::RequestRedo(shell);
    RunIdleFramesToQuiescence(window, shell, 6);
    EditorShellTestAccess::RequestRedo(shell);
    RunIdleFramesToQuiescence(window, shell, 6);

    savedSvg = std::string(EditorShellTestAccess::App(shell).document().document().source());
  }

  auto reopenOptions = OptionsWithSource(savedSvg, "rigged-character-reopened.svg");
  reopenOptions.showTimeline = true;
  EditorShell reopened(window, std::move(reopenOptions));
  ASSERT_THAT(reopened.valid(), testing::IsTrue());
  RunIdleFramesToQuiescence(window, reopened, 6);
  auto reopenedBone2 =
      EditorShellTestAccess::App(reopened).document().document().querySelector("#Bone2");
  ASSERT_THAT(reopenedBone2, testing::Ne(std::nullopt));
  EditorShellTestAccess::App(reopened).setSelection(*reopenedBone2);
  RunIdleFramesToQuiescence(window, reopened, 4);
  const Box2d reopenedAction = EditorShellTestAccess::MotionActionRect(reopened);
  ASSERT_THAT(reopenedAction.width(), testing::Gt(0.0));
  ClickScreenPoint(
      window, reopened,
      ImVec2(static_cast<float>((reopenedAction.topLeft.x + reopenedAction.bottomRight.x) * 0.5),
             static_cast<float>((reopenedAction.topLeft.y + reopenedAction.bottomRight.y) * 0.5)));
  EditorShellTestAccess::SeekMotionFrame(reopened, 24);
  RunIdleFramesToQuiescence(window, reopened, 6);
  const auto& reopenedHandles = EditorShellTestAccess::StageHandles(reopened);
  const auto reopenedBone2Handle =
      std::find_if(reopenedHandles.begin(), reopenedHandles.end(),
                   [&](const auto& h) { return h.target.id() == "Bone2"; });
  ASSERT_THAT(reopenedBone2Handle, testing::Ne(reopenedHandles.end()));
  EXPECT_THAT(reopenedBone2Handle->tip.x, testing::DoubleNear(154.0, 3.0));
  EXPECT_THAT(reopenedBone2Handle->tip.y, testing::DoubleNear(126.0, 3.0));
}

namespace {

void DragScreenPoints(gui::EditorWindow& window, EditorShell& shell, ImVec2 start, ImVec2 end) {
  ImGuiIO& io = ImGui::GetIO();
  io.AddMousePosEvent(start.x, start.y);
  RunShellFrame(window, shell);
  io.AddMouseButtonEvent(0, true);
  RunShellFrame(window, shell);
  io.AddMousePosEvent((start.x + end.x) * 0.5f, (start.y + end.y) * 0.5f);
  RunShellFrame(window, shell);
  io.AddMousePosEvent(end.x, end.y);
  RunShellFrame(window, shell);
  io.AddMouseButtonEvent(0, false);
  RunIdleFramesToQuiescence(window, shell, 6);
}

ImVec2 MotionSheetPoint(float windowWidth, float dockTop, int rowIndex, int frame) {
  const float gutter = std::clamp(windowWidth * 0.20f, 108.0f, 220.0f);
  const float first = gutter + 12.0f;
  const float last = windowWidth - 16.0f;
  const float x = first + (last - first) * static_cast<float>(frame) / 48.0f;
  const float y = dockTop + 46.0f + 28.0f + static_cast<float>(rowIndex) * 32.0f + 15.0f;
  return ImVec2(x, y);
}

}  // namespace

TEST(EditorShellTest, CanvasTimelinePillShowsForAnimatedSvgReopensAfterCloseAndLoopsPlayback) {
  gui::EditorWindow window(TestWindowOptions({
      .title = "Donner EditorShell timeline pill and loop playback",
      .initialWidth = 1280,
      .initialHeight = 800,
      .enableFramebufferReadback = true,
  }));
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  {
    EditorShell staticShell(window, OptionsWithSource(kTwoKeyArtworkSvg, "static-badge.svg"));
    ASSERT_THAT(staticShell.valid(), testing::IsTrue());
    RunIdleFramesToQuiescence(window, staticShell, 4);
    EXPECT_THAT(EditorShellTestAccess::CanvasTimelineControlRect(staticShell),
                testing::Eq(std::nullopt));
  }

  constexpr std::string_view kAnimatedBadgeSvg = R"svg(
<svg xmlns="http://www.w3.org/2000/svg" width="240" height="160" viewBox="0 0 240 160">
  <rect width="240" height="160" fill="#f8fafc"/>
  <g id="badge" transform="translate(24 32)">
    <rect width="48" height="48" rx="10" fill="#2563eb"/>
    <animateTransform data-donner-motion="position" attributeName="transform" type="translate"
                      additive="sum" dur="2s" fill="freeze" calcMode="spline"
                      values="0 0;120 12" keyTimes="0;1" keySplines="0.333333 0 0.666667 1"/>
  </g>
</svg>)svg";

  EditorShell shell(window, OptionsWithSource(kAnimatedBadgeSvg, "animated-badge.svg"));
  ASSERT_THAT(shell.valid(), testing::IsTrue());
  RunIdleFramesToQuiescence(window, shell, 6);

  const std::optional<Box2d> pillRect = EditorShellTestAccess::CanvasTimelineControlRect(shell);
  ASSERT_THAT(pillRect, testing::Ne(std::nullopt));
  EXPECT_THAT(EditorShellTestAccess::MotionTimelineOpen(shell), testing::IsFalse());
  WriteMotionScreenshotIfRequested(CaptureShellFrame(window, shell), "ux-timeline-pill-closed.png");

  ClickScreenPoint(
      window, shell,
      ImVec2(static_cast<float>((pillRect->topLeft.x + pillRect->bottomRight.x) * 0.5),
             static_cast<float>((pillRect->topLeft.y + pillRect->bottomRight.y) * 0.5)));
  RunIdleFramesToQuiescence(window, shell, 4);
  EXPECT_THAT(EditorShellTestAccess::MotionTimelineOpen(shell), testing::IsTrue());
  EXPECT_THAT(EditorShellTestAccess::CanvasTimelineControlRect(shell), testing::Eq(std::nullopt));

  EXPECT_THAT(EditorShellTestAccess::MotionLoop(shell), testing::IsTrue());
  EditorShellTestAccess::ToggleMotionPlayback(shell);
  RunShellFrame(window, shell);
  EXPECT_THAT(EditorShellTestAccess::MotionPaused(shell), testing::IsFalse());
  EditorShellTestAccess::SetPreviewClockForTesting(shell, 0.0, 2.05);
  EditorShellTestAccess::TickMotionPreviewForTesting(shell, 2.05);
  EXPECT_THAT(EditorShellTestAccess::MotionPaused(shell), testing::IsFalse());
  EXPECT_THAT(EditorShellTestAccess::MotionFrame(shell), testing::Eq(0));

  EditorShellTestAccess::SetMotionLoop(shell, false);
  EditorShellTestAccess::SetPreviewClockForTesting(shell, 0.0, 2.05);
  RunShellFrame(window, shell);
  EXPECT_THAT(EditorShellTestAccess::MotionPaused(shell), testing::IsTrue());
  EXPECT_THAT(EditorShellTestAccess::MotionFrame(shell), testing::Eq(48));
}

TEST(EditorShellTest, InBetweenTweenCurveEditAndUnclippedCurvePopup) {
  gui::EditorWindow window(TestWindowOptions({
      .title = "Donner EditorShell in-between tween curve editor",
      .initialWidth = 1280,
      .initialHeight = 800,
      .enableFramebufferReadback = true,
  }));
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  constexpr std::string_view kAnimatedBadgeSvg = R"svg(
<svg xmlns="http://www.w3.org/2000/svg" width="240" height="160" viewBox="0 0 240 160">
  <rect width="240" height="160" fill="#f8fafc"/>
  <g id="badge" transform="translate(24 32)">
    <rect width="48" height="48" rx="10" fill="#2563eb"/>
    <animateTransform data-donner-motion="position" attributeName="transform" type="translate"
                      additive="sum" dur="2s" fill="freeze" calcMode="spline"
                      values="0 0;120 12" keyTimes="0;1" keySplines="0.333333 0 0.666667 1"/>
  </g>
</svg>)svg";

  auto options = OptionsWithSource(kAnimatedBadgeSvg, "tween-edit.svg");
  options.showTimeline = true;
  EditorShell shell(window, std::move(options));
  ASSERT_THAT(shell.valid(), testing::IsTrue());
  RunIdleFramesToQuiescence(window, shell, 6);

  auto badge = EditorShellTestAccess::App(shell).document().document().querySelector("#badge");
  ASSERT_THAT(badge, testing::Ne(std::nullopt));
  EditorShellTestAccess::SelectMotionTarget(shell, *badge);
  EditorShellTestAccess::SeekMotionFrame(shell, 24);
  RunIdleFramesToQuiescence(window, shell, 6);

  // INVARIANT: The coordinate probe targets the Tween control in the motion inspector bar.
  const float easeButtonX = 1280.0f - 151.0f + 60.0f;
  const float inspectorY = 800.0f - 49.0f + 24.0f;
  ClickScreenPoint(window, shell, ImVec2(easeButtonX, inspectorY));
  RunIdleFramesToQuiescence(window, shell, 4);
  WriteMotionScreenshotIfRequested(CaptureShellFrame(window, shell), "ux-curve-popup.png");

  // INVARIANT: These coordinates target the fourth preset, Ease out, and the popup's Apply action.
  const float popupLeft = std::clamp(1280.0f - 151.0f, 4.0f, 1280.0f - 284.0f);
  const float popupTop = (800.0f - 49.0f + 10.0f - 8.0f) - 234.0f;
  const float presetY = popupTop + 162.0f;
  ClickScreenPoint(window, shell, ImVec2(popupLeft + 16.0f + 150.0f + 20.0f, presetY));
  RunShellFrame(window, shell);
  ClickScreenPoint(window, shell, ImVec2(popupLeft + 16.0f + 244.0f - 20.0f, presetY + 44.0f));
  RunIdleFramesToQuiescence(window, shell, 6);

  EXPECT_THAT(EditorShellTestAccess::MotionFrame(shell), testing::Eq(24));
  const auto track = badge->querySelector("animateTransform");
  ASSERT_THAT(track, testing::Ne(std::nullopt));
  EXPECT_THAT(track->getAttribute("keySplines"),
              testing::Optional(testing::Eq(RcString("0 0 0.58 1"))));
}

TEST(EditorShellTest, MotionStageHitsThinLinesWithPointerTolerance) {
  gui::EditorWindow window(TestWindowOptions({
      .title = "Donner EditorShell motion stage tolerance",
      .initialWidth = 1280,
      .initialHeight = 800,
  }));
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  auto options = OptionsWithSource(R"svg(
<svg xmlns="http://www.w3.org/2000/svg" width="240" height="160" viewBox="0 0 240 160">
  <g id="rule">
    <line x1="10" y1="80" x2="230" y2="80" stroke="black" stroke-width="1"/>
    <animateTransform data-donner-motion="position" attributeName="transform" type="translate"
                      additive="sum" dur="2s" fill="freeze" calcMode="spline"
                      values="0 0;0 12" keyTimes="0;1" keySplines="0.333333 0 0.666667 1"/>
  </g>
</svg>)svg",
                                   "rule.svg");
  options.showTimeline = true;
  EditorShell shell(window, std::move(options));
  ASSERT_THAT(shell.valid(), testing::IsTrue());
  RunIdleFramesToQuiescence(window, shell, 6);
  const auto rule = EditorShellTestAccess::App(shell).document().document().querySelector("#rule");
  ASSERT_THAT(rule, testing::Ne(std::nullopt));
  EditorShellTestAccess::SelectMotionTarget(shell, *rule);
  EditorShellTestAccess::SeekMotionFrame(shell, 0);
  RunIdleFramesToQuiescence(window, shell, 6);

  // Far enough from the line's center and the origin that no stage control is under the pointer.
  const double pixel = 1.0 / shell.viewportForReadback().pixelsPerDocUnit();
  const double paintedEdge = 80.5;
  EXPECT_THAT(EditorShellTestAccess::HitsActiveMotionTarget(
                  shell, Vector2d(200, paintedEdge + 1.8 * pixel)),
              testing::IsTrue());
  EXPECT_THAT(EditorShellTestAccess::HitsActiveMotionTarget(
                  shell, Vector2d(200, paintedEdge + 2.2 * pixel)),
              testing::IsFalse());
}

TEST(EditorShellTest, KeyframeClickSnapDragRetimeDeleteAndUndo) {
  gui::EditorWindow window(TestWindowOptions({
      .title = "Donner EditorShell keyframe retime delete and undo",
      .initialWidth = 1280,
      .initialHeight = 800,
      .enableFramebufferReadback = true,
  }));
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  constexpr std::string_view kThreeKeySvg = R"svg(
<svg xmlns="http://www.w3.org/2000/svg" width="240" height="160" viewBox="0 0 240 160">
  <rect width="240" height="160" fill="#f8fafc"/>
  <g id="badge" transform="translate(24 32)">
    <rect width="48" height="48" rx="10" fill="#2563eb"/>
    <animateTransform data-donner-motion="position" attributeName="transform" type="translate"
                      additive="sum" dur="2s" fill="freeze" calcMode="spline"
                      values="0 0;60 20;120 0" keyTimes="0;0.25;1"
                      keySplines="0.333333 0 0.666667 1;0.333333 0 0.666667 1"/>
  </g>
</svg>)svg";

  auto options = OptionsWithSource(kThreeKeySvg, "retime-delete.svg");
  options.showTimeline = true;
  EditorShell shell(window, std::move(options));
  ASSERT_THAT(shell.valid(), testing::IsTrue());
  RunIdleFramesToQuiescence(window, shell, 6);

  const float dockTop = EditorShellTestAccess::MotionDockTop(shell);
  ASSERT_THAT(dockTop, testing::Gt(0.0f));

  const ImVec2 key12 = MotionSheetPoint(1280.0f, dockTop, 0, 12);
  const ImVec2 key24 = MotionSheetPoint(1280.0f, dockTop, 0, 24);
  DragScreenPoints(window, shell, key12, key24);
  EXPECT_THAT(EditorShellTestAccess::MotionFrame(shell), testing::Eq(24));

  auto track = EditorShellTestAccess::App(shell).document().document().querySelector(
      "#badge > animateTransform");
  ASSERT_THAT(track, testing::Ne(std::nullopt));
  EXPECT_THAT(track->getAttribute("keyTimes"), testing::Optional(testing::Eq(RcString("0;0.5;1"))));

  ImGuiIO& io = ImGui::GetIO();
  io.AddKeyEvent(ImGuiKey_Delete, true);
  RunShellFrame(window, shell);
  io.AddKeyEvent(ImGuiKey_Delete, false);
  RunIdleFramesToQuiescence(window, shell, 6);

  track = EditorShellTestAccess::App(shell).document().document().querySelector(
      "#badge > animateTransform");
  ASSERT_THAT(track, testing::Ne(std::nullopt));
  EXPECT_THAT(track->getAttribute("keyTimes"), testing::Optional(testing::Eq(RcString("0;1"))));

  EditorShellTestAccess::RequestUndo(shell);
  RunIdleFramesToQuiescence(window, shell, 6);
  track = EditorShellTestAccess::App(shell).document().document().querySelector(
      "#badge > animateTransform");
  ASSERT_THAT(track, testing::Ne(std::nullopt));
  EXPECT_THAT(track->getAttribute("keyTimes"), testing::Optional(testing::Eq(RcString("0;0.5;1"))));
}

TEST(EditorShellTest, AutoKeyPersistsAcrossBonesDraftRevertAndCelExposureSpans) {
  gui::EditorWindow window(TestWindowOptions({
      .title = "Donner EditorShell auto-key persistence cel spans and draft revert",
      .initialWidth = 1280,
      .initialHeight = 800,
      .enableFramebufferReadback = true,
  }));
  if (!window.valid()) {
    GTEST_SKIP() << "GL-backed hidden editor window is unavailable on this host";
  }

  constexpr std::string_view kCharacterSvg = R"svg(
<svg xmlns="http://www.w3.org/2000/svg" width="240" height="200" viewBox="0 0 240 200">
  <defs>
    <g id="cel-idle"><circle cx="52" cy="54" r="14" fill="#fde68a"/></g>
    <g id="cel-windup"><circle cx="52" cy="54" r="14" fill="#fbbf24"/></g>
    <g id="cel-strike"><circle cx="52" cy="54" r="14" fill="#f97316"/></g>
  </defs>
  <rect width="240" height="200" fill="#f1f5f9"/>
  <use id="head" href="#cel-idle">
    <animate data-donner-motion="drawing" attributeName="href" calcMode="discrete"
             dur="2s" fill="freeze" values="#cel-idle;#cel-windup;#cel-strike"
             keyTimes="0;0.25;0.625"/>
  </use>
  <g transform="translate(100 84)">
    <g id="Shoulder" data-donner-bone-end="0 44">
      <animateTransform data-donner-motion="rotation" attributeName="transform" type="rotate"
                        additive="sum" dur="2s" fill="freeze" calcMode="spline"
                        values="0;0;-25" keyTimes="0;0.375;1"
                        keySplines="1 0 1 0;0.333333 0 0.666667 1"/>
      <g transform="translate(-100 -84)">
        <rect x="92" y="80" width="16" height="48" rx="8" fill="#60a5fa"/>
      </g>
      <g transform="translate(0 44)">
        <g id="Elbow" data-donner-bone-end="0 42">
          <animateTransform data-donner-motion="rotation" attributeName="transform" type="rotate"
                            additive="sum" dur="2s" fill="freeze" calcMode="spline"
                            values="0;-30" keyTimes="0;1" keySplines="0.333333 0 0.666667 1"/>
          <g transform="translate(-100 -128)">
            <rect x="93" y="126" width="14" height="44" rx="7" fill="#3b82f6"/>
          </g>
        </g>
      </g>
    </g>
  </g>
</svg>)svg";

  auto options = OptionsWithSource(kCharacterSvg, "character-spans.svg");
  options.showTimeline = true;
  EditorShell shell(window, std::move(options));
  ASSERT_THAT(shell.valid(), testing::IsTrue());
  RunIdleFramesToQuiescence(window, shell, 6);

  auto shoulder =
      EditorShellTestAccess::App(shell).document().document().querySelector("#Shoulder");
  auto elbow = EditorShellTestAccess::App(shell).document().document().querySelector("#Elbow");
  ASSERT_THAT(shoulder, testing::Ne(std::nullopt));
  ASSERT_THAT(elbow, testing::Ne(std::nullopt));

  EditorShellTestAccess::SelectMotionTarget(shell, *shoulder);
  EditorShellTestAccess::SetMotionRecording(shell, true);
  RunIdleFramesToQuiescence(window, shell, 4);
  EditorShellTestAccess::SelectMotionTarget(shell, *elbow);
  RunIdleFramesToQuiescence(window, shell, 4);
  EXPECT_THAT(EditorShellTestAccess::MotionRecording(shell), testing::IsTrue());

  EditorShellTestAccess::SetMotionRecording(shell, false);
  EditorShellTestAccess::SeekMotionFrame(shell, 24);
  RunIdleFramesToQuiescence(window, shell, 6);
  const auto& handles = EditorShellTestAccess::StageHandles(shell);
  const auto elbowHandle = std::find_if(handles.begin(), handles.end(),
                                        [](const auto& h) { return h.target.id() == "Elbow"; });
  ASSERT_THAT(elbowHandle, testing::Ne(handles.end()));
  DragStageDocumentPoints(window, shell, elbowHandle->tip, Vector2d(150.0, 118.0));
  RunIdleFramesToQuiescence(window, shell, 4);
  WriteMotionScreenshotIfRequested(CaptureShellFrame(window, shell), "ux-cel-and-draft-pose.png");

  const auto elbowTrack = EditorShellTestAccess::App(shell).document().document().querySelector(
      "#Elbow > animateTransform");
  ASSERT_THAT(elbowTrack, testing::Ne(std::nullopt));
  EXPECT_THAT(elbowTrack->getAttribute("keyTimes"),
              testing::Optional(testing::Eq(RcString("0;1"))));
}

constexpr std::string_view kInlineSvgImageSource =
    R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64">
  <image id="image" width="16" height="16"
         href="data:image/svg+xml;utf8,%3Csvg%20xmlns='http://www.w3.org/2000/svg'%20width='4'%20height='4'%3E%3Crect%20width='4'%20height='4'%20fill='green'/%3E%3C/svg%3E"/>
  <path id="path" d="M20 20h20v20h-20z"/>
</svg>)svg";

TEST(EditorShellTest, OpensAndSelectsInADocumentWithAnInlineSvgImage) {
  gui::EditorWindow window = MakeHiddenWindow();
  EditorShell shell(window, OptionsWithSource(kInlineSvgImageSource));
  ASSERT_THAT(shell.valid(), testing::IsTrue());
  RunIdleFramesToQuiescence(window, shell, 3);

  EditorApp& app = EditorShellTestAccess::App(shell);
  app.setSelection(app.document().document().querySelector("#path"));
  RunIdleFramesToQuiescence(window, shell, 2);
  const std::optional<svg::SVGElement> hit = app.hitTest(Vector2d(30, 30));
  ASSERT_THAT(hit, testing::Ne(std::nullopt));
  EXPECT_THAT(hit->id(), testing::Eq(RcString("path")));
}

TEST(EditorShellTest, AcceptsAnInlineSvgImageFromAnEditAfterTheFirstRender) {
  gui::EditorWindow window = MakeHiddenWindow();
  EditorShell shell(
      window,
      OptionsWithSource(R"(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64"/>)"));
  ASSERT_THAT(shell.valid(), testing::IsTrue());
  RunIdleFramesToQuiescence(window, shell, 2);

  EditorApp& app = EditorShellTestAccess::App(shell);
  app.applyMutation(EditorCommand::ReplaceDocumentCommand(std::string(kInlineSvgImageSource)));
  ASSERT_THAT(app.flushFrame(), testing::IsTrue());
  RunIdleFramesToQuiescence(window, shell, 3);
  const std::optional<svg::SVGElement> hit = app.hitTest(Vector2d(30, 30));
  ASSERT_THAT(hit, testing::Ne(std::nullopt));
  EXPECT_THAT(hit->id(), testing::Eq(RcString("path")));
}

TEST(EditorShellTest, OpensDocumentsWithInlineSvgImagesThatDoNotLoad) {
  std::string tooLarge = "%3Csvg%20xmlns='http://www.w3.org/2000/svg'%3E";
  for (int i = 0; i < 70000; ++i) {
    tooLarge += "%3Cg/%3E";
  }
  tooLarge += "%3C/svg%3E";
  for (const std::string& image :
       {std::string("%3Csvg%20xmlns='http://www.w3.org/2000/svg'%3E"), tooLarge}) {
    SCOPED_TRACE(image.size());
    gui::EditorWindow window = MakeHiddenWindow();
    EditorShell shell(
        window,
        OptionsWithSource(R"(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64">)"
                          R"(<image width="16" height="16" href="data:image/svg+xml;utf8,)" +
                          image + R"("/><path id="path" d="M20 20h20v20h-20z"/></svg>)"));
    ASSERT_THAT(shell.valid(), testing::IsTrue());
    RunIdleFramesToQuiescence(window, shell, 3);
    EditorApp& app = EditorShellTestAccess::App(shell);
    const std::optional<svg::SVGElement> hit = app.hitTest(Vector2d(30, 30));
    ASSERT_THAT(hit, testing::Ne(std::nullopt));
    EXPECT_THAT(hit->id(), testing::Eq(RcString("path")));
  }
}

TEST(EditorShellTest, AcceptsAnInlineSvgImageLoadedBeforeTheFirstRender) {
  gui::EditorWindow window = MakeHiddenWindow();
  EditorShell shell(window, OptionsWithSource(kInlineSvgImageSource));
  ASSERT_THAT(shell.valid(), testing::IsTrue());
  EditorApp& app = EditorShellTestAccess::App(shell);
  ASSERT_THAT(app.document().document().threadingMode(),
              testing::Eq(svg::ThreadingMode::SingleThreaded));
  svg::Renderer renderer;
  renderer.draw(app.document().document());
  RunIdleFramesToQuiescence(window, shell, 3);
  EXPECT_THAT(app.document().document().threadingMode(),
              testing::Eq(svg::ThreadingMode::ConcurrentDom));
  const std::optional<svg::SVGElement> hit = app.hitTest(Vector2d(30, 30));
  ASSERT_THAT(hit, testing::Ne(std::nullopt));
  EXPECT_THAT(hit->id(), testing::Eq(RcString("path")));
}

TEST(EditorShellTest, ReplacesASelectedDocumentWithOneThatHasAnInlineSvgImage) {
  gui::EditorWindow window = MakeHiddenWindow();
  EditorShell shell(
      window, OptionsWithSource(R"(<svg xmlns="http://www.w3.org/2000/svg" width="64" )"
                                R"(height="64"><path id="path" d="M20 20h20v20h-20z"/></svg>)"));
  ASSERT_THAT(shell.valid(), testing::IsTrue());
  RunIdleFramesToQuiescence(window, shell, 2);
  EditorApp& app = EditorShellTestAccess::App(shell);
  app.setSelection(app.document().document().querySelector("#path"));
  RunIdleFramesToQuiescence(window, shell, 2);
  app.applyMutation(EditorCommand::ReplaceDocumentCommand(std::string(kInlineSvgImageSource)));
  RunIdleFramesToQuiescence(window, shell, 3);
  RunFramesUntilDisplayedSelectionBounds(window, shell);
  const std::optional<svg::SVGElement> hit = app.hitTest(Vector2d(30, 30));
  ASSERT_THAT(hit, testing::Ne(std::nullopt));
  EXPECT_THAT(hit->id(), testing::Eq(RcString("path")));
}
}  // namespace donner::editor
