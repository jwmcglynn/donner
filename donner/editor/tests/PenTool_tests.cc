#include "donner/editor/PenTool.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <limits>
#include <optional>
#include <ostream>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include "donner/base/BezierUtils.h"
#include "donner/base/MathUtils.h"
#include "donner/base/tests/BaseTestUtils.h"
#include "donner/editor/DocumentSyncController.h"
#include "donner/editor/EditablePath.h"
#include "donner/editor/EditorApp.h"
#include "donner/editor/OverlayRenderer.h"
#include "donner/editor/SelectTool.h"
#include "donner/editor/SelectionAabb.h"
#include "donner/editor/TextEditor.h"
#include "donner/svg/SVGElement.h"
#include "donner/svg/SVGGraphicsElement.h"
#include "donner/svg/SVGPathElement.h"
#include "donner/svg/properties/PropertyRegistry.h"
#include "donner/svg/renderer/Renderer.h"
#include "donner/svg/renderer/tests/RgbaTestMatchers.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"

namespace donner::editor {

/// Name hover intents in matcher failures instead of printing raw bytes.
void PrintTo(PenHoverIntent intent, std::ostream* os) {
  switch (intent) {
    case PenHoverIntent::PlaceAnchor: *os << "PlaceAnchor"; return;
    case PenHoverIntent::ClosePath: *os << "ClosePath"; return;
    case PenHoverIntent::DragAnchor: *os << "DragAnchor"; return;
    case PenHoverIntent::InsertAnchor: *os << "InsertAnchor"; return;
  }
  *os << "PenHoverIntent(" << static_cast<int>(intent) << ")";
}

namespace {

constexpr std::string_view kEmptySvg =
    R"(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100"></svg>)";

constexpr std::string_view kSelfClosingEmptySvg =
    R"(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100"/>)";

constexpr std::string_view kXmlDeclarationSvg =
    R"(<?xml version="1.0" encoding="UTF-8"?>
<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
  <g id="layer"></g>
</svg>)";

constexpr std::string_view kOpenPathSvg =
    R"(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
         <path id="p" d="M 0 0 L 10 0" fill="none" stroke="black"/>
       </svg>)";

/// Capture pen-path overlay chrome the same way the editor does on a click frame.
SelectionChromeSnapshot CapturePenChromeSnapshot(EditorApp& app) {
  return OverlayRenderer::captureChromeSnapshot(
      std::span<const svg::SVGElement>(app.selectedElements()), std::nullopt, Transform2d(),
      std::nullopt, std::span<const svg::SVGElement>(), std::nullopt,
      SelectionChromeDetail::PathOutlinesOnly);
}

std::array<std::uint8_t, 4> PixelAt(const svg::RendererBitmap& bitmap, int x, int y) {
  const std::size_t offset =
      static_cast<std::size_t>(y) * bitmap.rowBytes + static_cast<std::size_t>(x) * 4u;
  return {
      bitmap.pixels[offset + 0u],
      bitmap.pixels[offset + 1u],
      bitmap.pixels[offset + 2u],
      bitmap.pixels[offset + 3u],
  };
}

/// One cubic piece of an editable path; straight segments use their endpoints as handles.
struct CubicPiece {
  Vector2d p0;
  Vector2d p1;
  Vector2d p2;
  Vector2d p3;
};

/// The cubic pieces of \p pathData in drawing order, or none when it does not parse.
std::vector<CubicPiece> CubicPiecesOf(std::string_view pathData) {
  std::vector<CubicPiece> pieces;
  const std::optional<EditablePath> path = EditablePath::Parse(pathData);
  if (!path.has_value()) {
    return pieces;
  }

  for (const EditableSubpath& subpath : path->subpaths()) {
    for (std::size_t i = 0; i < subpath.segmentCount(); ++i) {
      const EditableAnchor& from = subpath.anchors[i];
      const EditableAnchor& to = subpath.anchors[(i + 1) % subpath.anchors.size()];
      pieces.push_back(CubicPiece{.p0 = from.point,
                                  .p1 = from.outHandle.value_or(from.point),
                                  .p2 = to.inHandle.value_or(to.point),
                                  .p3 = to.point});
    }
  }
  return pieces;
}

/// Largest distance from evenly spaced samples of \p from to the nearest point of \p to.
double MaxDistanceFrom(const std::vector<CubicPiece>& from, const std::vector<CubicPiece>& to) {
  constexpr int kSamplesPerPiece = 32;
  double maxDistance = 0.0;
  for (const CubicPiece& piece : from) {
    for (int i = 0; i <= kSamplesPerPiece; ++i) {
      const Vector2d sample = EvalCubic(piece.p0, piece.p1, piece.p2, piece.p3,
                                        static_cast<double>(i) / kSamplesPerPiece);
      double nearest = std::numeric_limits<double>::infinity();
      for (const CubicPiece& candidate : to) {
        nearest = std::min(nearest, NearestPointOnCubic(candidate.p0, candidate.p1, candidate.p2,
                                                        candidate.p3, sample)
                                        .distanceSquared);
      }
      maxDistance = std::max(maxDistance, std::sqrt(nearest));
    }
  }
  return maxDistance;
}

/// Matches path data that traces the same curve as \p expectedPathData within \p tolerance, in
/// both directions, regardless of how the curve is split into segments.
MATCHER_P2(TracesSameCurveAs, expectedPathData, tolerance,
           "traces the same curve as \"" + std::string(expectedPathData) + "\"") {
  const std::vector<CubicPiece> actual = CubicPiecesOf(arg);
  const std::vector<CubicPiece> expected = CubicPiecesOf(expectedPathData);
  if (actual.empty() || expected.empty()) {
    *result_listener << "has no segments to compare";
    return false;
  }

  const double distance =
      std::max(MaxDistanceFrom(actual, expected), MaxDistanceFrom(expected, actual));
  *result_listener << "whose largest distance from the expected curve is " << distance;
  return distance <= tolerance;
}

class PenToolTest : public ::testing::Test {
protected:
  void SetUp() override { ASSERT_TRUE(app.loadFromString(kEmptySvg)); }

  svg::SVGPathElement path() {
    auto element = app.document().document().querySelector("path");
    EXPECT_TRUE(element.has_value());
    return element->cast<svg::SVGPathElement>();
  }

  EditorApp app;
  PenTool tool;
};

class PenClickReleaseTest : public PenToolTest, public ::testing::WithParamInterface<bool> {
protected:
  void Release(const Vector2d& point) {
    if (GetParam()) {
      tool.deferMouseUp(app, point);
      tool.flushPendingDrag(app);
    } else {
      tool.onMouseUp(app, point);
    }
  }

  void MakeSmoothDraft() {
    tool.onMouseDown(app, Vector2d(10, 10), MouseModifiers{});
    tool.onMouseUp(app, Vector2d(10, 10));
    ASSERT_THAT(app.flushFrame(), ::testing::IsTrue());
    tool.onMouseDown(app, Vector2d(50, 10), MouseModifiers{});
    tool.onMouseMove(app, Vector2d(50, 30), true);
    tool.onMouseUp(app, Vector2d(50, 30));
    ASSERT_THAT(app.flushFrame(), ::testing::IsTrue());
  }
};

TEST_P(PenClickReleaseTest, NearEndpointClickResumesWithoutMovingOrRecordingUndo) {
  ASSERT_THAT(app.loadFromString(kOpenPathSvg), ::testing::IsTrue());
  const auto selected = app.document().document().querySelector("#p");
  ASSERT_THAT(selected, ::testing::Optional(::testing::_));
  app.setSelection(*selected);
  const auto history = app.undoTimeline().entryCount();
  tool.onMouseDown(app, Vector2d(11, 1), MouseModifiers{});
  Release(Vector2d(11, 1));
  EXPECT_THAT(app.flushFrame(), ::testing::IsFalse());
  EXPECT_THAT(path().d(), ::testing::Eq("M 0 0 L 10 0"));
  EXPECT_THAT(tool.isDrafting(), ::testing::IsTrue());
  EXPECT_THAT(app.undoTimeline().entryCount(), ::testing::Eq(history));
}

TEST_P(PenClickReleaseTest, NearAnchorOptionClickConvertsWithoutMoving) {
  ASSERT_NO_FATAL_FAILURE(MakeSmoothDraft());
  MouseModifiers option;
  option.option = true;
  tool.onMouseDown(app, Vector2d(51, 11), option);
  Release(Vector2d(51, 11));
  ASSERT_THAT(app.flushFrame(), ::testing::IsTrue());
  EXPECT_THAT(path().d(), ::testing::Eq("M 10 10 L 50 10"));
  EXPECT_THAT(tool.isDrafting(), ::testing::IsTrue());
}

TEST_P(PenClickReleaseTest, NearLastAnchorClickRetractsWithoutMoving) {
  ASSERT_NO_FATAL_FAILURE(MakeSmoothDraft());
  tool.onMouseDown(app, Vector2d(51, 11), MouseModifiers{});
  Release(Vector2d(51, 11));
  ASSERT_THAT(app.flushFrame(), ::testing::IsTrue());
  EXPECT_THAT(path().d(), ::testing::Eq("M 10 10 C 10 10 50 -10 50 10"));
  tool.onMouseDown(app, Vector2d(90, 10), MouseModifiers{});
  tool.onMouseUp(app, Vector2d(90, 10));
  ASSERT_THAT(app.flushFrame(), ::testing::IsTrue());
  EXPECT_THAT(path().d(), ::testing::Eq("M 10 10 C 10 10 50 -10 50 10 L 90 10"));
}

TEST_P(PenClickReleaseTest, ReleaseOnlyMovementStillMovesAndHasOneUndoEntry) {
  ASSERT_THAT(app.loadFromString(kOpenPathSvg), ::testing::IsTrue());
  const auto selected = app.document().document().querySelector("#p");
  ASSERT_THAT(selected, ::testing::Optional(::testing::_));
  app.setSelection(*selected);
  const auto history = app.undoTimeline().entryCount();
  tool.onMouseDown(app, Vector2d(11, 1), MouseModifiers{});
  Release(Vector2d(20, 5));
  ASSERT_THAT(app.flushFrame(), ::testing::IsTrue());
  EXPECT_THAT(path().d(), ::testing::Eq("M 0 0 L 20 5"));
  EXPECT_THAT(app.undoTimeline().entryCount(), ::testing::Eq(history + 1));
  app.undo();
  (void)app.flushFrame();
  EXPECT_THAT(path().d(), ::testing::Eq("M 0 0 L 10 0"));
  app.redo();
  (void)app.flushFrame();
  EXPECT_THAT(path().d(), ::testing::Eq("M 0 0 L 20 5"));
}

TEST_P(PenClickReleaseTest, StationaryHeldSampleDoesNotMoveButReturningDragStillCommits) {
  ASSERT_THAT(app.loadFromString(kOpenPathSvg), ::testing::IsTrue());
  const auto selected = app.document().document().querySelector("#p");
  ASSERT_THAT(selected, ::testing::Optional(::testing::_));
  app.setSelection(*selected);
  const auto history = app.undoTimeline().entryCount();
  tool.onMouseDown(app, Vector2d(11, 1), MouseModifiers{});
  tool.onMouseMove(app, Vector2d(11, 1), true);
  EXPECT_THAT(tool.activePathData(), ::testing::Eq("M 0 0 L 10 0"));
  tool.onMouseMove(app, Vector2d(20, 5), true);
  tool.onMouseMove(app, Vector2d(11, 1), true);
  Release(Vector2d(11, 1));
  ASSERT_THAT(app.flushFrame(), ::testing::IsTrue());
  EXPECT_THAT(path().d(), ::testing::Eq("M 0 0 L 11 1"));
  EXPECT_THAT(tool.isDrafting(), ::testing::IsFalse());
  EXPECT_THAT(app.undoTimeline().entryCount(), ::testing::Eq(history + 1));
  app.undo();
  (void)app.flushFrame();
  EXPECT_THAT(path().d(), ::testing::Eq("M 0 0 L 10 0"));
}

INSTANTIATE_TEST_SUITE_P(DirectAndDeferred, PenClickReleaseTest, ::testing::Bool());

TEST_F(PenToolTest, BusyDragKeepsOnlyLatestGeometryUntilIdleCommitAndRelease) {
  tool.onMouseDown(app, Vector2d(10, 20), MouseModifiers{});
  ASSERT_TRUE(app.flushFrame());
  tool.onMouseUp(app, Vector2d(10, 20));
  tool.onMouseDown(app, Vector2d(50, 20), MouseModifiers{});
  ASSERT_TRUE(app.flushFrame());
  const std::string before(path().d());
  for (int i = 0; i < 100; ++i) {
    tool.onMouseMove(app, Vector2d(20 + i, 30), true, MouseModifiers{}, true);
  }
  EXPECT_FALSE(app.document().hasPendingMutations());
  EXPECT_EQ(path().d(), before);
  const auto latest = tool.previewPath();
  ASSERT_THAT(latest, testing::Ne(nullptr));
  // A release with no preceding move must still preserve its final sample.
  tool.deferMouseUp(app, Vector2d(130, 40));
  EXPECT_TRUE(tool.isDraggingAnchor());
  EXPECT_FALSE(app.document().hasPendingMutations());
  EXPECT_EQ(path().d(), before);
  tool.flushPendingDrag(app);
  EXPECT_FALSE(tool.isDraggingAnchor());
  ASSERT_TRUE(app.flushFrame());
  EXPECT_THAT(std::string(path().d()), testing::HasSubstr("-30 0 50 20"));
}

TEST_F(PenToolTest, DeferredReleaseFreezesItsGestureUntilTheNextPressIsAdmitted) {
  tool.onMouseDown(app, {10, 20}, MouseModifiers{});
  ASSERT_TRUE(app.flushFrame());
  tool.onMouseUp(app, {10, 20});
  tool.onMouseDown(app, {50, 20}, MouseModifiers{});
  ASSERT_TRUE(app.flushFrame());
  tool.deferMouseUp(app, {130, 40});
  const Path released = *tool.previewPath();
  // The shell buffers the next press while busy, but still samples its held pointer.
  tool.onMouseMove(app, {200, 100}, true, MouseModifiers{}, true);
  tool.deferMouseUp(app, {220, 120});
  EXPECT_THAT(*tool.previewPath(), testing::Eq(released));
  EXPECT_FALSE(app.document().hasPendingMutations());
  tool.flushPendingDrag(app);
  ASSERT_TRUE(app.flushFrame());
  EXPECT_THAT(std::string(path().d()), testing::HasSubstr("-30 0 50 20"));
  EXPECT_FALSE(tool.isDraggingAnchor());
  tool.onMouseDown(app, {200, 100}, MouseModifiers{});
  tool.onMouseUp(app, {200, 100});
  tool.commitOpenPath(app);
  (void)app.flushFrame();
  EXPECT_THAT(std::string(path().d()), testing::HasSubstr("200 100"));
  EXPECT_EQ(app.undoTimeline().entryCount(), 1u);
  app.undo();
  (void)app.flushFrame();
  EXPECT_THAT(app.document().document().querySelector("path"), testing::Eq(std::nullopt));
  app.redo();
  (void)app.flushFrame();
  EXPECT_THAT(app.document().document().querySelector("path"), testing::Ne(std::nullopt));
}

TEST_F(PenToolTest, DeferredPenGeometryCannotMutateAChangedSelection) {
  tool.onMouseDown(app, Vector2d(10, 20), MouseModifiers{});
  ASSERT_TRUE(app.flushFrame());
  const auto original = path();
  tool.onMouseMove(app, Vector2d(30, 40), true, MouseModifiers{}, true);
  app.setSelection(std::nullopt);
  EXPECT_THAT(tool.previewPathForSelection(app), testing::Eq(nullptr));
  EXPECT_FALSE(app.document().hasPendingMutations());
  tool.flushPendingDrag(app);
  EXPECT_FALSE(tool.isDrafting());
  EXPECT_FALSE(app.document().hasPendingMutations());
  EXPECT_EQ(original.d(), "M 10 20");
}

TEST_F(PenToolTest, DeferredReleaseCommitsOneUndoablePathAndRedoRestoresIt) {
  tool.onMouseDown(app, {10, 20}, MouseModifiers{});
  tool.onMouseUp(app, {10, 20});
  ASSERT_TRUE(app.flushFrame());
  tool.onMouseDown(app, {50, 20}, MouseModifiers{});
  ASSERT_TRUE(app.flushFrame());
  tool.onMouseMove(app, {80, 60}, true, MouseModifiers{}, true);
  tool.deferMouseUp(app, {90, 60});
  tool.flushPendingDrag(app);
  ASSERT_TRUE(app.flushFrame());
  ASSERT_TRUE(tool.commitOpenPath(app));
  ASSERT_TRUE(app.flushFrame());
  const std::string committed(path().d());
  app.undo();
  app.flushFrame();
  EXPECT_THAT(app.document().document().querySelector("path"), testing::Eq(std::nullopt));
  app.redo();
  app.flushFrame();
  EXPECT_EQ(path().d(), committed);
}

TEST_F(PenToolTest, CancelRetiresDeferredGeometryWithoutResurrectingTheDraft) {
  tool.onMouseDown(app, {10, 20}, MouseModifiers{});
  ASSERT_TRUE(app.flushFrame());
  tool.onMouseMove(app, {30, 40}, true, MouseModifiers{}, true);
  tool.deferMouseUp(app, {40, 50});
  tool.cancel(app);
  ASSERT_TRUE(app.flushFrame());
  tool.flushPendingDrag(app);
  EXPECT_FALSE(app.document().hasPendingMutations());
  EXPECT_FALSE(tool.isDrafting());
  EXPECT_THAT(app.document().document().querySelector("path"), testing::Eq(std::nullopt));
}

TEST_F(PenToolTest, DocumentReplacementInvalidatesDeferredGeometryEvenWithASelectedPath) {
  tool.onMouseDown(app, {10, 20}, MouseModifiers{});
  ASSERT_TRUE(app.flushFrame());
  tool.onMouseMove(app, {30, 40}, true, MouseModifiers{}, true);
  tool.deferMouseUp(app, {40, 50});
  ASSERT_TRUE(app.loadFromString(kOpenPathSvg));
  app.setSelection(*app.document().document().querySelector("#p"));
  EXPECT_THAT(tool.previewPathForSelection(app), testing::Eq(nullptr));
  EXPECT_FALSE(app.document().hasPendingMutations());
  tool.flushPendingDrag(app);
  EXPECT_FALSE(tool.isDrafting());
  EXPECT_FALSE(app.document().hasPendingMutations());
  EXPECT_EQ(path().d(), "M 0 0 L 10 0");
}

TEST_F(PenToolTest, PreviewWorkIsCachedAndBoundedDuringNearLimitPointerStorms) {
  for (const std::size_t count : {PenTool::kMaximumPreviewPoints, std::size_t(128 * 1024 - 1)}) {
    EditorApp app;
    PenTool tool;
    std::string data = "M0 0";
    for (std::size_t i = 1; i < count; ++i) {
      data += (i % 2 == 0) ? "l1-1" : "l1 1";
    }
    ASSERT_TRUE(app.loadFromString("<svg xmlns=\"http://www.w3.org/2000/svg\"><path id=\"p\" d=\"" +
                                   data + "\" fill=\"none\" stroke=\"black\"/></svg>"));
    const auto selected = app.document().document().querySelector("#p");
    ASSERT_THAT(selected, testing::Ne(std::nullopt))
        << "point count " << count << testing::PrintToString(app.document().parseDiagnostics());
    app.setSelection(*selected);
    const auto parsed = selected->cast<svg::SVGPathElement>().computedSpline();
    ASSERT_THAT(parsed, testing::Ne(std::nullopt));
    ASSERT_EQ(parsed->points().size(), count);
    tool.cancel();
    tool.onMouseDown(app, {0, 0}, MouseModifiers{.command = true});
    ASSERT_TRUE(tool.isDraggingAnchor());
    const auto serialized = tool.serializationCountForDiagnostics();
    const auto initialWork = tool.previewWorkForDiagnostics();
    const auto began = std::chrono::steady_clock::now();
    for (int i = 1; i <= 1000; ++i) {
      tool.onMouseMove(app, {double(i) / 10.0, 2}, true, MouseModifiers{}, true);
      EXPECT_EQ(tool.hoverIntentAt(app, {double(i) / 10.0, 2}, MouseModifiers{}),
                PenHoverIntent::DragAnchor);
    }
    EXPECT_EQ(tool.serializationCountForDiagnostics(), serialized);
    EXPECT_EQ(tool.previewWorkForDiagnostics(), initialWork);
    const auto preview = tool.previewPathForSelection(app);
    if (count == PenTool::kMaximumPreviewPoints) {
      ASSERT_THAT(preview, testing::Ne(nullptr));
      EXPECT_LE(preview->points().size(), PenTool::kMaximumPreviewPoints);
      EXPECT_LE(tool.previewWorkForDiagnostics() - initialWork, PenTool::kMaximumPreviewPoints + 1);
    } else {
      EXPECT_THAT(preview, testing::Eq(nullptr));
      EXPECT_EQ(tool.previewWorkForDiagnostics(), initialWork);
    }
    const auto builtWork = tool.previewWorkForDiagnostics();
    for (int frame = 0; frame < 100; ++frame) {
      EXPECT_THAT(tool.previewPathForSelection(app), testing::Eq(preview));
    }
    EXPECT_EQ(tool.previewWorkForDiagnostics(), builtWork);
    EXPECT_FALSE(app.document().hasPendingMutations());
    RecordProperty("preview_points_" + std::to_string(count), count);
    RecordProperty("preview_work_" + std::to_string(count), builtWork - initialWork);
    RecordProperty("pointer_storm_us_" + std::to_string(count),
                   std::chrono::duration_cast<std::chrono::microseconds>(
                       std::chrono::steady_clock::now() - began)
                       .count());
  }
}

TEST_F(PenToolTest, FirstClickInsertsSelectedPath) {
  tool.onMouseDown(app, Vector2d(10.0, 20.0), MouseModifiers{});
  ASSERT_TRUE(app.flushFrame());

  svg::SVGPathElement inserted = path();
  EXPECT_EQ(inserted.d(), "M 10 20");
  ASSERT_EQ(app.selectedElements().size(), 1u);
  EXPECT_EQ(app.selectedElements().front(), inserted);
  const std::string source(app.document().document().source());
  const std::size_t pathOffset = source.find(R"(<path d="M 10 20")");
  const std::size_t svgCloseOffset = source.find("</svg>");
  ASSERT_NE(pathOffset, std::string::npos);
  ASSERT_NE(svgCloseOffset, std::string::npos);
  EXPECT_LT(pathOffset, svgCloseOffset);
}

TEST_F(PenToolTest, FirstClickUsesActivePaintStyle) {
  app.setActiveFill("#112233");
  app.setActiveStroke("#445566");
  app.setActiveStrokeWidth(2.5);

  tool.onMouseDown(app, Vector2d(10.0, 20.0), MouseModifiers{});
  ASSERT_TRUE(app.flushFrame());

  svg::SVGPathElement inserted = path();
  // Paint is seeded as a single inline `style` attribute (CSS), not as
  // individual fill/stroke/stroke-width presentation attributes.
  EXPECT_EQ(inserted.getAttribute("style"), "fill: #112233; stroke: #445566; stroke-width: 2.5");
  EXPECT_FALSE(inserted.getAttribute("fill").has_value());
  EXPECT_FALSE(inserted.getAttribute("stroke").has_value());
  EXPECT_FALSE(inserted.getAttribute("stroke-width").has_value());
}

TEST_F(PenToolTest, NewPathReusesSelectedShapeComputedPaint) {
  ASSERT_TRUE(app.loadFromString(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
      <style>.paint { fill: none; stroke: #f0b429; stroke-width: 5; }</style>
      <rect id="reference" class="paint" width="20" height="20"/>
    </svg>
  )svg"));
  const auto selected = app.document().document().querySelector("#reference");
  ASSERT_THAT(selected, testing::Optional(testing::_));
  app.setSelection(*selected);

  tool.onMouseDown(app, Vector2d(50.0, 50.0), MouseModifiers{});
  ASSERT_TRUE(app.flushFrame());
  const auto paint = path().getAttribute("style");
  ASSERT_THAT(paint, testing::Optional(testing::_));
  EXPECT_EQ(std::string(*paint), "fill: none; stroke: #f0b429; stroke-width: 5");
}

TEST_F(PenToolTest, NewPathKeepsSelectedPaintAfterDeselecting) {
  ASSERT_TRUE(app.loadFromString(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
      <g color="#123456" fill="currentColor" stroke="none">
        <rect id="reference" width="20" height="20"/>
      </g>
    </svg>
  )svg"));
  const auto selected = app.document().document().querySelector("#reference");
  ASSERT_THAT(selected, testing::Optional(testing::_));
  app.setSelection(*selected);
  app.clearSelection();

  tool.onMouseDown(app, Vector2d(50.0, 50.0), MouseModifiers{});
  ASSERT_TRUE(app.flushFrame());
  const auto paint = path().getAttribute("style");
  ASSERT_THAT(paint, testing::Optional(testing::_));
  EXPECT_EQ(std::string(*paint), "fill: #123456; stroke: none; stroke-width: 1");
}

TEST_F(PenToolTest, NewPathPreservesSelectedPaintReferenceAndStrokeWidthUnits) {
  ASSERT_TRUE(app.loadFromString(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
      <defs><linearGradient id="gold paint"><stop stop-color="gold"/></linearGradient></defs>
      <rect id="reference" width="20" height="20"
            style='fill: url(#gold\20 paint); stroke: #12345680; stroke-width: 2mm'/>
    </svg>
  )svg"));
  const auto selected = app.document().document().querySelector("#reference");
  ASSERT_THAT(selected, testing::Optional(testing::_));
  app.setSelection(*selected);
  tool.onMouseDown(app, Vector2d(50.0, 50.0), MouseModifiers{});
  ASSERT_TRUE(app.flushFrame());
  const auto paint = path().getAttribute("style");
  ASSERT_THAT(paint, testing::Optional(testing::_));
  EXPECT_EQ(std::string(*paint),
            R"(fill: url(#gold\20 paint); stroke: #12345680; stroke-width: 2mm)");
  EXPECT_THAT(path().getComputedStyle().fill.get(),
              testing::Eq(selected->getComputedStyle().fill.get()));
  EXPECT_THAT(path().getComputedStyle().strokeWidth.get(),
              testing::Optional(testing::Eq(Lengthd(2.0, Lengthd::Unit::Mm))));
}

TEST_F(PenToolTest, FirstClickExpandsSelfClosingSvgRoot) {
  ASSERT_TRUE(app.loadFromString(kSelfClosingEmptySvg));

  tool.onMouseDown(app, Vector2d(10.0, 20.0), MouseModifiers{});
  ASSERT_TRUE(app.flushFrame());

  const std::string source(app.document().document().source());
  const std::size_t pathOffset = source.find(R"(<path d="M 10 20")");
  const std::size_t svgCloseOffset = source.find("</svg>");
  ASSERT_NE(pathOffset, std::string::npos);
  ASSERT_NE(svgCloseOffset, std::string::npos);
  EXPECT_LT(pathOffset, svgCloseOffset);
  EXPECT_NE(source.find(R"(height="100"><path)"), std::string::npos);
}

TEST_F(PenToolTest, FirstClickInsertsInsideSvgWithXmlDeclaration) {
  ASSERT_TRUE(app.loadFromString(kXmlDeclarationSvg));

  tool.onMouseDown(app, Vector2d(10.0, 20.0), MouseModifiers{});
  ASSERT_TRUE(app.flushFrame());

  const std::string source(app.document().document().source());
  const std::size_t pathOffset = source.find(R"(<path d="M 10 20")");
  const std::size_t svgCloseOffset = source.find("</svg>");
  ASSERT_NE(pathOffset, std::string::npos);
  ASSERT_NE(svgCloseOffset, std::string::npos);
  EXPECT_LT(pathOffset, svgCloseOffset);
}

TEST_F(PenToolTest, NewPathGoesIntoTheInsertionTargetInItsUserSpace) {
  ASSERT_TRUE(
      app.loadFromString(R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
      <g id="layer" transform="translate(10 20) scale(2)"/>
    </svg>)svg"));

  tool.onMouseDown(app, Vector2d(30.0, 40.0), MouseModifiers{});
  tool.onMouseUp(app, Vector2d(30.0, 40.0));
  ASSERT_TRUE(app.flushFrame());
  tool.onMouseDown(app, Vector2d(50.0, 40.0), MouseModifiers{});
  tool.onMouseUp(app, Vector2d(50.0, 40.0));
  ASSERT_TRUE(app.flushFrame());

  const std::optional<svg::SVGElement> parent = path().parentElement();
  ASSERT_THAT(parent, testing::Ne(std::nullopt));
  EXPECT_EQ(parent->id().str(), "layer");
  EXPECT_EQ(path().d(), "M 10 10 L 20 10")
      << "anchors under the pointer at (30, 40) and (50, 40) are written in the layer's space";
}

// Drawing, closing and undoing a path in a transformed layer is one undo step that restores the
// document, and redo brings back the closed path in the layer's coordinates.
TEST_F(PenToolTest, ClosedPathInATransformedLayerUndoesAndRedoesAsOneStep) {
  ASSERT_TRUE(
      app.loadFromString(R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
      <g id="layer" transform="translate(10 20) scale(2)"/>
    </svg>)svg"));
  const std::string before(app.document().document().source());
  for (const Vector2d& point : {Vector2d(30, 40), Vector2d(50, 40), Vector2d(50, 60)}) {
    tool.onMouseDown(app, point, MouseModifiers{});
    tool.onMouseUp(app, point);
    (void)app.flushFrame();
  }
  tool.onMouseDown(app, Vector2d(30, 40), MouseModifiers{});
  tool.onMouseUp(app, Vector2d(30, 40));
  (void)app.flushFrame();
  ASSERT_FALSE(tool.isDrafting()) << "clicking the visible start closes the path";
  EXPECT_EQ(path().d(), "M 10 10 L 20 10 L 20 20 Z");
  ASSERT_EQ(app.undoTimeline().entryCount(), 1u);

  app.undo();
  (void)app.flushFrame();
  EXPECT_EQ(std::string(app.document().document().source()), before);
  app.redo();
  (void)app.flushFrame();
  EXPECT_EQ(path().d(), "M 10 10 L 20 10 L 20 20 Z");
  EXPECT_EQ(path().parentElement()->id().str(), "layer");
}

// A path drawn in a transformed layer stays editable where it is drawn: its visible endpoint
// resumes it, a click at the position its layer coordinates would have in document space grabs
// nothing, and an anchor drag moves the anchor under the pointer.
TEST_F(PenToolTest, PathDrawnInATransformedLayerIsEditableWhereItIsDrawn) {
  ASSERT_TRUE(
      app.loadFromString(R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
      <g id="layer" transform="translate(10 20) scale(2)"/>
    </svg>)svg"));
  const auto click = [this](const Vector2d& point, const MouseModifiers& modifiers) {
    tool.onMouseDown(app, point, modifiers);
    tool.onMouseUp(app, point);
    (void)app.flushFrame();
  };
  click(Vector2d(30.0, 40.0), MouseModifiers{});
  click(Vector2d(50.0, 40.0), MouseModifiers{});
  ASSERT_TRUE(tool.commitOpenPath(app));
  (void)app.flushFrame();
  ASSERT_EQ(path().d(), "M 10 10 L 20 10");
  const std::size_t history = app.undoTimeline().entryCount();

  // The end anchor is at layer (20, 10), drawn at document (50, 40); document (20, 10) is empty.
  tool.onMouseDown(app, Vector2d(20.0, 10.0), MouseModifiers{.command = true});
  EXPECT_FALSE(tool.isDraggingAnchor()) << "no anchor is drawn at the stale position";
  tool.onMouseUp(app, Vector2d(20.0, 10.0));
  (void)app.flushFrame();
  EXPECT_EQ(path().d(), "M 10 10 L 20 10");

  click(Vector2d(50.0, 40.0), MouseModifiers{});
  EXPECT_TRUE(tool.isDrafting()) << "the visible endpoint resumes the path";
  click(Vector2d(50.0, 60.0), MouseModifiers{});
  ASSERT_TRUE(tool.commitOpenPath(app));
  (void)app.flushFrame();
  EXPECT_EQ(path().d(), "M 10 10 L 20 10 L 20 20");

  // Drag the first anchor, drawn at document (30, 40), to document (40, 60): layer (15, 20).
  tool.onMouseDown(app, Vector2d(30.0, 40.0), MouseModifiers{.command = true});
  ASSERT_TRUE(tool.isDraggingAnchor());
  tool.onMouseMove(app, Vector2d(40.0, 60.0), /*buttonHeld=*/true, MouseModifiers{});
  tool.onMouseUp(app, Vector2d(40.0, 60.0));
  (void)app.flushFrame();
  EXPECT_EQ(path().d(), "M 15 20 L 20 10 L 20 20");
  EXPECT_EQ(app.undoTimeline().entryCount(), history + 2) << "the resume and the drag";
}

TEST_F(PenToolTest, FirstClickInsertsInsideDonnerSplashRoot) {
  std::ifstream splashStream("donner_splash.svg");
  ASSERT_TRUE(splashStream.is_open());
  std::ostringstream splashBuffer;
  splashBuffer << splashStream.rdbuf();
  const std::string splashSource = splashBuffer.str();
  ASSERT_TRUE(app.loadFromString(splashSource));

  tool.onMouseDown(app, Vector2d(10.0, 20.0), MouseModifiers{});
  ASSERT_TRUE(app.flushFrame());

  const std::string source(app.document().document().source());
  const std::size_t pathOffset = source.find(R"(<path d="M 10 20")");
  const std::size_t svgCloseOffset = source.rfind("</svg>");
  ASSERT_NE(pathOffset, std::string::npos);
  ASSERT_NE(svgCloseOffset, std::string::npos);
  EXPECT_LT(pathOffset, svgCloseOffset);
}

TEST_F(PenToolTest, OverlayChromeIncludesNewAnchorOnSameFlush) {
  // First click places the initial anchor; capturing chrome here mirrors the
  // editor capturing overlay chrome on the click frame and instantiates the
  // cached computed path for the new <path>.
  tool.onMouseDown(app, Vector2d(10.0, 20.0), MouseModifiers{});
  ASSERT_TRUE(app.flushFrame());
  (void)CapturePenChromeSnapshot(app);
  tool.onMouseUp(app, Vector2d(10.0, 20.0));

  // Second click appends a segment. Chrome captured after the same flush - with
  // no async render in between - must already include the new segment's anchor.
  // A stale capture here is the user-visible "overlay only updates on the next
  // mousemove" bug.
  tool.onMouseDown(app, Vector2d(30.0, 40.0), MouseModifiers{});
  ASSERT_TRUE(app.flushFrame());
  tool.onMouseUp(app, Vector2d(30.0, 40.0));

  const SelectionChromeSnapshot snapshot = CapturePenChromeSnapshot(app);
  ASSERT_FALSE(snapshot.paths.empty());
  EXPECT_THAT(snapshot.pathAnchorPointsDoc, testing::Contains(Vector2d(30.0, 40.0)))
      << "Overlay chrome captured on the click's own flush must contain the newly placed anchor.";
}

TEST_F(PenToolTest, SubsequentClicksAppendLineSegments) {
  tool.onMouseDown(app, Vector2d(10.0, 20.0), MouseModifiers{});
  ASSERT_TRUE(app.flushFrame());

  tool.onMouseDown(app, Vector2d(30.0, 40.0), MouseModifiers{});
  ASSERT_TRUE(app.flushFrame());

  EXPECT_EQ(path().d(), "M 10 20 L 30 40");
  EXPECT_TRUE(tool.isDrafting());
}

TEST_F(PenToolTest, RemoveLastAnchorPopsNewestPoint) {
  tool.onMouseDown(app, Vector2d(10.0, 20.0), MouseModifiers{});
  ASSERT_TRUE(app.flushFrame());
  tool.onMouseDown(app, Vector2d(30.0, 40.0), MouseModifiers{});
  ASSERT_TRUE(app.flushFrame());
  tool.onMouseDown(app, Vector2d(50.0, 60.0), MouseModifiers{});
  tool.onMouseUp(app, Vector2d(50.0, 60.0));
  ASSERT_TRUE(app.flushFrame());
  ASSERT_EQ(path().d(), "M 10 20 L 30 40 L 50 60");

  ASSERT_TRUE(tool.removeLastAnchor(app));
  ASSERT_TRUE(app.flushFrame());
  EXPECT_EQ(path().d(), "M 10 20 L 30 40");
  EXPECT_TRUE(tool.isDrafting()) << "removing an anchor keeps the draft session alive";
}

TEST_F(PenToolTest, RemoveLastAnchorOnLoneAnchorDiscardsDraft) {
  tool.onMouseDown(app, Vector2d(10.0, 20.0), MouseModifiers{});
  tool.onMouseUp(app, Vector2d(10.0, 20.0));
  ASSERT_TRUE(app.flushFrame());
  ASSERT_TRUE(tool.isDrafting());

  ASSERT_TRUE(tool.removeLastAnchor(app));
  ASSERT_TRUE(app.flushFrame());
  EXPECT_FALSE(tool.isDrafting());
  EXPECT_FALSE(app.hasSelection()) << "discarding a lone-anchor draft removes the created path";
}

TEST_F(PenToolTest, CancelCreatedDraftRemovesPathAndSelection) {
  tool.onMouseDown(app, Vector2d(10.0, 20.0), MouseModifiers{});
  ASSERT_TRUE(app.flushFrame());
  ASSERT_TRUE(tool.isDrafting());
  ASSERT_TRUE(app.hasSelection());

  tool.cancel(app);
  ASSERT_TRUE(app.flushFrame());

  EXPECT_FALSE(tool.isDrafting());
  EXPECT_FALSE(app.hasSelection());
  EXPECT_FALSE(app.document().document().querySelector("path").has_value());
}

TEST_F(PenToolTest, CancelWithoutDraftIsNoOp) {
  const std::string before(app.document().document().source());

  tool.cancel(app);

  EXPECT_FALSE(app.flushFrame());
  EXPECT_FALSE(tool.isDrafting());
  EXPECT_EQ(app.document().document().source(), before);
}

TEST_F(PenToolTest, RemoveLastAnchorIsNoOpDuringDrag) {
  tool.onMouseDown(app, Vector2d(10.0, 20.0), MouseModifiers{});
  ASSERT_TRUE(app.flushFrame());
  tool.onMouseDown(app, Vector2d(30.0, 40.0), MouseModifiers{});
  ASSERT_TRUE(tool.isDraggingAnchor());

  EXPECT_FALSE(tool.removeLastAnchor(app))
      << "an active drag owns the newest anchor; Backspace must not yank it mid-gesture";
}

TEST_F(PenToolTest, BoundsIncludeNewestPointAfterImmediateIdleFlush) {
  tool.onMouseDown(app, Vector2d(10.0, 20.0), MouseModifiers{});
  ASSERT_TRUE(app.flushFrame());

  tool.onMouseDown(app, Vector2d(80.0, 90.0), MouseModifiers{});
  ASSERT_TRUE(app.flushFrame());

  const std::vector<Box2d> bounds =
      SnapshotSelectionWorldBounds(std::span<const svg::SVGElement>(app.selectedElements()));
  ASSERT_EQ(bounds.size(), 1u);
  EXPECT_LE(bounds.front().topLeft.x, 10.0);
  EXPECT_LE(bounds.front().topLeft.y, 20.0);
  EXPECT_GE(bounds.front().bottomRight.x, 80.0);
  EXPECT_GE(bounds.front().bottomRight.y, 90.0);
}

TEST_F(PenToolTest, ConsecutiveClicksBeforeFlushStayInsideSvgRoot) {
  TextEditor textEditor;
  textEditor.setText(kEmptySvg);
  textEditor.resetTextChanged();
  DocumentSyncController controller{std::string(kEmptySvg)};
  SelectTool selectTool;

  tool.onMouseDown(app, Vector2d(10.0, 20.0), MouseModifiers{});
  tool.onMouseDown(app, Vector2d(30.0, 40.0), MouseModifiers{});
  ASSERT_TRUE(app.flushFrame());
  controller.applyPendingWritebacks(app, selectTool, textEditor);

  EXPECT_EQ(textEditor.getText(), app.document().document().source());
  const std::size_t pathOffset = textEditor.getText().find(R"(d="M 10 20 L 30 40")");
  const std::size_t svgCloseOffset = textEditor.getText().find("</svg>");
  ASSERT_NE(pathOffset, std::string::npos);
  ASSERT_NE(svgCloseOffset, std::string::npos);
  EXPECT_LT(pathOffset, svgCloseOffset);
}

TEST_F(PenToolTest, DraggingPlacedPointCreatesCubicHandles) {
  tool.onMouseDown(app, Vector2d(10.0, 10.0), MouseModifiers{});
  tool.onMouseMove(app, Vector2d(20.0, 10.0), /*buttonHeld=*/true);
  tool.onMouseUp(app, Vector2d(20.0, 10.0));
  ASSERT_TRUE(app.flushFrame());

  tool.onMouseDown(app, Vector2d(40.0, 10.0), MouseModifiers{});
  tool.onMouseMove(app, Vector2d(40.0, 30.0), /*buttonHeld=*/true);

  EXPECT_EQ(tool.activePathData(), "M 10 10 C 20 10 40 -10 40 10");

  tool.onMouseUp(app, Vector2d(40.0, 30.0));
  ASSERT_TRUE(app.flushFrame());

  EXPECT_EQ(path().d(), "M 10 10 C 20 10 40 -10 40 10");
}

TEST_F(PenToolTest, DraggingAnchorUpdatesDomPathBeforeMouseUp) {
  tool.onMouseDown(app, Vector2d(10.0, 10.0), MouseModifiers{});
  tool.onMouseUp(app, Vector2d(10.0, 10.0));
  ASSERT_TRUE(app.flushFrame());

  tool.onMouseDown(app, Vector2d(40.0, 10.0), MouseModifiers{});
  tool.onMouseMove(app, Vector2d(40.0, 30.0), /*buttonHeld=*/true);
  ASSERT_TRUE(app.flushFrame());

  EXPECT_EQ(path().d(), "M 10 10 C 10 10 40 -10 40 10")
      << "The real SVG path must update while the anchor drag is in progress, before mouseup.";
}

TEST_F(PenToolTest, RepeatedAnchorDragAtSamePointDoesNotQueueDuplicatePathMutation) {
  tool.onMouseDown(app, Vector2d(10.0, 10.0), MouseModifiers{});
  tool.onMouseUp(app, Vector2d(10.0, 10.0));
  ASSERT_TRUE(app.flushFrame());

  tool.onMouseDown(app, Vector2d(40.0, 10.0), MouseModifiers{});
  ASSERT_TRUE(app.flushFrame());

  tool.onMouseMove(app, Vector2d(40.0, 30.0), /*buttonHeld=*/true);
  ASSERT_TRUE(app.document().hasPendingMutations());
  ASSERT_TRUE(app.flushFrame());
  const std::uint64_t versionAfterDrag = app.document().currentFrameVersion();

  tool.onMouseMove(app, Vector2d(40.0, 30.0), /*buttonHeld=*/true);
  EXPECT_FALSE(app.document().hasPendingMutations())
      << "Holding the mouse still must not keep the live document ahead of the overlay.";
  EXPECT_EQ(app.document().currentFrameVersion(), versionAfterDrag);
  EXPECT_EQ(path().d(), "M 10 10 C 10 10 40 -10 40 10");
}

// Hardening guard for the user-reported "pen path placed after </svg> so it
// never renders" symptom. The existing tests only assert source-substring order
// right after onMouseDown+flushFrame; this drives the FULL pen session through
// finalize (commitOpenPath - the Enter / tool-switch commit path), flushes, and
// then *re-parses* the serialized source to prove the new <path> is a direct
// child of the root <svg> (i.e. it actually renders), not merely that its bytes
// precede </svg>. The splice was already correct at the time this test was
// added; the test locks in that the finalize path keeps the path inside the
// root so the after-</svg> regression cannot silently return.
TEST_F(PenToolTest, FinalizedPenPathStaysInsideSvgRootSource) {
  tool.onMouseDown(app, Vector2d(10.0, 20.0), MouseModifiers{});
  ASSERT_TRUE(app.flushFrame());
  tool.onMouseDown(app, Vector2d(30.0, 40.0), MouseModifiers{});
  ASSERT_TRUE(app.flushFrame());
  tool.onMouseDown(app, Vector2d(60.0, 70.0), MouseModifiers{});
  ASSERT_TRUE(app.flushFrame());

  // Finalize the open path exactly as Enter / a tool switch does.
  ASSERT_TRUE(tool.commitOpenPath(app));
  ASSERT_TRUE(app.flushFrame());
  EXPECT_FALSE(tool.isDrafting());

  const std::string source(app.document().document().source());
  const std::size_t pathOffset = source.find("<path");
  const std::size_t svgCloseOffset = source.rfind("</svg>");
  ASSERT_NE(pathOffset, std::string::npos) << source;
  ASSERT_NE(svgCloseOffset, std::string::npos) << source;
  EXPECT_LT(pathOffset, svgCloseOffset)
      << "finalized pen path must be spliced inside the root <svg>, not after </svg>:\n"
      << source;
  EXPECT_EQ(source.find("<path", svgCloseOffset), std::string::npos)
      << "no <path> may appear after the root </svg>:\n"
      << source;

  // Re-parse the serialized source and confirm the path is a direct child of
  // the root <svg> - proof it renders, not just that the bytes precede </svg>.
  EditorApp reparsed;
  ASSERT_TRUE(reparsed.loadFromString(source)) << source;
  auto reparsedPath = reparsed.document().document().querySelector("path");
  ASSERT_TRUE(reparsedPath.has_value()) << source;
  const auto reparsedParent = reparsedPath->parentElement();
  ASSERT_TRUE(reparsedParent.has_value()) << source;
  EXPECT_EQ(*reparsedParent, reparsed.document().document().svgElement()) << source;
}

TEST_F(PenToolTest, CommitOpenPathIsNoOpWithoutDraftOrSingleAnchor) {
  EXPECT_FALSE(tool.commitOpenPath(app));

  tool.onMouseDown(app, Vector2d(10.0, 20.0), MouseModifiers{});
  tool.onMouseUp(app, Vector2d(10.0, 20.0));
  ASSERT_TRUE(app.flushFrame());

  EXPECT_FALSE(tool.commitOpenPath(app));
  EXPECT_FALSE(app.flushFrame());
  EXPECT_TRUE(tool.isDrafting());
  EXPECT_EQ(path().d(), "M 10 20");
}

TEST_F(PenToolTest, DragControlPointUsesAlignedCouplingOnSmoothAnchor) {
  // Place a corner anchor, then a smooth anchor via click-drag so the path is
  // "M 10 10 C 10 10 50 -10 50 10" with mirrored handles on (50,10).
  tool.onMouseDown(app, Vector2d(10.0, 10.0), MouseModifiers{});
  tool.onMouseUp(app, Vector2d(10.0, 10.0));
  ASSERT_TRUE(app.flushFrame());

  tool.onMouseDown(app, Vector2d(50.0, 10.0), MouseModifiers{});
  tool.onMouseMove(app, Vector2d(50.0, 30.0), /*buttonHeld=*/true);
  tool.onMouseUp(app, Vector2d(50.0, 30.0));
  ASSERT_TRUE(app.flushFrame());
  ASSERT_EQ(tool.activePathData(), "M 10 10 C 10 10 50 -10 50 10");

  // Grab the smooth anchor's outgoing handle at (50,30) and drag it to
  // (70,10). The incoming handle must rotate to stay collinear while keeping
  // its original length (20).
  tool.onMouseDown(app, Vector2d(50.0, 30.0), MouseModifiers{});
  ASSERT_TRUE(tool.isDraggingAnchor());
  tool.onMouseMove(app, Vector2d(70.0, 10.0), /*buttonHeld=*/true);
  tool.onMouseUp(app, Vector2d(70.0, 10.0));
  ASSERT_TRUE(app.flushFrame());

  EXPECT_EQ(path().d(), "M 10 10 C 10 10 30 10 50 10");
}

TEST_F(PenToolTest, OptionDragControlPointBreaksCoupling) {
  tool.onMouseDown(app, Vector2d(10.0, 10.0), MouseModifiers{});
  tool.onMouseUp(app, Vector2d(10.0, 10.0));
  ASSERT_TRUE(app.flushFrame());

  tool.onMouseDown(app, Vector2d(50.0, 10.0), MouseModifiers{});
  tool.onMouseMove(app, Vector2d(50.0, 30.0), /*buttonHeld=*/true);
  tool.onMouseUp(app, Vector2d(50.0, 30.0));
  ASSERT_TRUE(app.flushFrame());

  // Alt/Option-drag the outgoing handle: the incoming handle (50,-10) must
  // stay put while the outgoing handle follows the pointer.
  MouseModifiers option;
  option.option = true;
  tool.onMouseDown(app, Vector2d(50.0, 30.0), option);
  ASSERT_TRUE(tool.isDraggingAnchor());
  tool.onMouseMove(app, Vector2d(70.0, 30.0), /*buttonHeld=*/true, option);
  tool.onMouseUp(app, Vector2d(70.0, 30.0));
  ASSERT_TRUE(app.flushFrame());

  EXPECT_EQ(path().d(), "M 10 10 C 10 10 50 -10 50 10");
  EXPECT_EQ(tool.activePathData(), "M 10 10 C 10 10 50 -10 50 10");
}

TEST_F(PenToolTest, ShiftDragControlPointConstrainsAngle) {
  tool.onMouseDown(app, Vector2d(10.0, 10.0), MouseModifiers{});
  tool.onMouseUp(app, Vector2d(10.0, 10.0));
  ASSERT_TRUE(app.flushFrame());

  tool.onMouseDown(app, Vector2d(50.0, 10.0), MouseModifiers{});
  tool.onMouseMove(app, Vector2d(50.0, 30.0), /*buttonHeld=*/true);
  tool.onMouseUp(app, Vector2d(50.0, 30.0));
  ASSERT_TRUE(app.flushFrame());

  // Shift-drag the outgoing handle toward (74,16): nearest 45-degree axis from
  // the anchor (50,10) is horizontal, so the handle projects onto y = 10.
  MouseModifiers shift;
  shift.shift = true;
  tool.onMouseDown(app, Vector2d(50.0, 30.0), MouseModifiers{});
  tool.onMouseMove(app, Vector2d(74.0, 16.0), /*buttonHeld=*/true, shift);
  tool.onMouseUp(app, Vector2d(74.0, 16.0));
  ASSERT_TRUE(app.flushFrame());

  EXPECT_EQ(path().d(), "M 10 10 C 10 10 30 10 50 10");
}

TEST_F(PenToolTest, DragIncomingControlPointUsesAlignedCouplingOnSmoothAnchor) {
  tool.onMouseDown(app, Vector2d(10.0, 10.0), MouseModifiers{});
  tool.onMouseUp(app, Vector2d(10.0, 10.0));
  ASSERT_TRUE(app.flushFrame());

  tool.onMouseDown(app, Vector2d(50.0, 10.0), MouseModifiers{});
  tool.onMouseMove(app, Vector2d(50.0, 30.0), /*buttonHeld=*/true);
  tool.onMouseUp(app, Vector2d(50.0, 30.0));
  ASSERT_TRUE(app.flushFrame());

  // Grab the smooth anchor's incoming handle at (50,-10). Dragging it to the
  // left keeps the outgoing handle collinear on the opposite side, so the next
  // appended segment starts with an outgoing handle at (70,10).
  tool.onMouseDown(app, Vector2d(50.0, -10.0), MouseModifiers{});
  ASSERT_TRUE(tool.isDraggingAnchor());
  tool.onMouseMove(app, Vector2d(30.0, 10.0), /*buttonHeld=*/true);
  tool.onMouseUp(app, Vector2d(30.0, 10.0));
  ASSERT_TRUE(app.flushFrame());

  EXPECT_EQ(path().d(), "M 10 10 C 10 10 30 10 50 10");

  tool.onMouseDown(app, Vector2d(90.0, 10.0), MouseModifiers{});
  tool.onMouseUp(app, Vector2d(90.0, 10.0));
  ASSERT_TRUE(app.flushFrame());

  EXPECT_EQ(path().d(), "M 10 10 C 10 10 30 10 50 10 C 70 10 90 10 90 10");
}

TEST_F(PenToolTest, DragAnchorMovesPointAndHandles) {
  tool.onMouseDown(app, Vector2d(10.0, 10.0), MouseModifiers{});
  tool.onMouseUp(app, Vector2d(10.0, 10.0));
  ASSERT_TRUE(app.flushFrame());

  tool.onMouseDown(app, Vector2d(50.0, 10.0), MouseModifiers{});
  tool.onMouseMove(app, Vector2d(50.0, 30.0), /*buttonHeld=*/true);
  tool.onMouseUp(app, Vector2d(50.0, 30.0));
  ASSERT_TRUE(app.flushFrame());

  // Drag the smooth anchor itself from (50,10) to (60,20): the anchor and both
  // handles translate together.
  tool.onMouseDown(app, Vector2d(50.0, 10.0), MouseModifiers{});
  ASSERT_TRUE(tool.isDraggingAnchor());
  tool.onMouseMove(app, Vector2d(60.0, 20.0), /*buttonHeld=*/true);
  tool.onMouseUp(app, Vector2d(60.0, 20.0));
  ASSERT_TRUE(app.flushFrame());

  EXPECT_EQ(path().d(), "M 10 10 C 10 10 60 0 60 20");
}

TEST_F(PenToolTest, ClickLastAnchorRetractsOnlyOutgoingHandle) {
  tool.onMouseDown(app, Vector2d(10.0, 10.0), MouseModifiers{});
  tool.onMouseUp(app, Vector2d(10.0, 10.0));
  ASSERT_TRUE(app.flushFrame());

  tool.onMouseDown(app, Vector2d(50.0, 10.0), MouseModifiers{});
  tool.onMouseMove(app, Vector2d(50.0, 30.0), /*buttonHeld=*/true);
  tool.onMouseUp(app, Vector2d(50.0, 30.0));
  ASSERT_TRUE(app.flushFrame());
  ASSERT_EQ(path().d(), "M 10 10 C 10 10 50 -10 50 10");

  // Click (no drag) on the draft's last anchor retracts only its OUTGOING
  // handle: the segment INTO the anchor keeps its curvature, and the next
  // segment starts straight.
  tool.onMouseDown(app, Vector2d(50.0, 10.0), MouseModifiers{});
  tool.onMouseUp(app, Vector2d(50.0, 10.0));
  ASSERT_TRUE(app.flushFrame());
  EXPECT_EQ(path().d(), "M 10 10 C 10 10 50 -10 50 10")
      << "the incoming curvature must survive the retract";
  EXPECT_TRUE(tool.isDrafting());

  tool.onMouseDown(app, Vector2d(90.0, 10.0), MouseModifiers{});
  tool.onMouseUp(app, Vector2d(90.0, 10.0));
  ASSERT_TRUE(app.flushFrame());
  EXPECT_EQ(path().d(), "M 10 10 C 10 10 50 -10 50 10 L 90 10")
      << "the segment after the retracted anchor starts straight";
}

TEST_F(PenToolTest, AltClickSmoothAnchorConvertsToCorner) {
  tool.onMouseDown(app, Vector2d(10.0, 10.0), MouseModifiers{});
  tool.onMouseUp(app, Vector2d(10.0, 10.0));
  ASSERT_TRUE(app.flushFrame());

  tool.onMouseDown(app, Vector2d(50.0, 10.0), MouseModifiers{});
  tool.onMouseMove(app, Vector2d(50.0, 30.0), /*buttonHeld=*/true);
  tool.onMouseUp(app, Vector2d(50.0, 30.0));
  ASSERT_TRUE(app.flushFrame());

  tool.onMouseDown(app, Vector2d(90.0, 10.0), MouseModifiers{});
  tool.onMouseUp(app, Vector2d(90.0, 10.0));
  ASSERT_TRUE(app.flushFrame());
  ASSERT_EQ(path().d(), "M 10 10 C 10 10 50 -10 50 10 C 50 30 90 10 90 10");

  // Alt/Option-click (no drag) on the smooth middle anchor converts it to a
  // corner: both handles retract and the adjacent segments straighten.
  MouseModifiers option;
  option.option = true;
  tool.onMouseDown(app, Vector2d(50.0, 10.0), option);
  tool.onMouseUp(app, Vector2d(50.0, 10.0));
  ASSERT_TRUE(app.flushFrame());

  EXPECT_EQ(path().d(), "M 10 10 L 50 10 L 90 10");
  EXPECT_TRUE(tool.isDrafting());
}

TEST_F(PenToolTest, AltClickCornerAnchorConvertsToSmooth) {
  tool.onMouseDown(app, Vector2d(10.0, 10.0), MouseModifiers{});
  tool.onMouseUp(app, Vector2d(10.0, 10.0));
  ASSERT_TRUE(app.flushFrame());
  tool.onMouseDown(app, Vector2d(50.0, 10.0), MouseModifiers{});
  tool.onMouseUp(app, Vector2d(50.0, 10.0));
  ASSERT_TRUE(app.flushFrame());
  tool.onMouseDown(app, Vector2d(90.0, 50.0), MouseModifiers{});
  tool.onMouseUp(app, Vector2d(90.0, 50.0));
  ASSERT_TRUE(app.flushFrame());
  ASSERT_EQ(path().d(), "M 10 10 L 50 10 L 90 50");

  // Alt/Option-click on the corner middle anchor converts it to a smooth
  // point: mirrored handles along the neighbor chord turn both adjacent
  // segments into curves.
  MouseModifiers option;
  option.option = true;
  tool.onMouseDown(app, Vector2d(50.0, 10.0), option);
  tool.onMouseUp(app, Vector2d(50.0, 10.0));
  ASSERT_TRUE(app.flushFrame());

  const std::string d(std::string_view(path().d()));
  EXPECT_THAT(d, ::testing::StartsWith("M 10 10 C 10 10 "));
  EXPECT_THAT(d, ::testing::Not(::testing::HasSubstr("L")))
      << "both segments adjacent to the smoothed anchor must be curves: " << d;
  EXPECT_TRUE(tool.isDrafting());
}

TEST_F(PenToolTest, AltClickClosedContourEndpointSynthesizesWrappedSmoothHandles) {
  constexpr std::string_view kClosedPathSvg =
      R"(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
           <path id="c" d="M 10 10 L 40 10 L 40 40 Z" fill="none" stroke="black"/>
         </svg>)";
  ASSERT_TRUE(app.loadFromString(kClosedPathSvg));
  auto selected = app.document().document().querySelector("#c");
  ASSERT_TRUE(selected.has_value());
  app.setSelection(*selected);

  MouseModifiers option;
  option.option = true;
  tool.onMouseDown(app, Vector2d(10.0, 10.0), option);
  tool.onMouseUp(app, Vector2d(10.0, 10.0));
  ASSERT_TRUE(app.flushFrame());

  const std::string d(std::string_view(selected->cast<svg::SVGPathElement>().d()));
  EXPECT_THAT(d, ::testing::StartsWith("M 10 10 C "))
      << "the wrapped next neighbor should give the first segment an outgoing handle: " << d;
  EXPECT_THAT(d, ::testing::HasSubstr(" Z"))
      << "smooth conversion of a closed endpoint must preserve closure: " << d;
  EXPECT_FALSE(tool.isDrafting());
}

TEST_F(PenToolTest, ClickDragOnCloseShapesClosingAnchorHandles) {
  tool.onMouseDown(app, Vector2d(10.0, 10.0), MouseModifiers{});
  tool.onMouseUp(app, Vector2d(10.0, 10.0));
  ASSERT_TRUE(app.flushFrame());
  tool.onMouseDown(app, Vector2d(70.0, 10.0), MouseModifiers{});
  tool.onMouseUp(app, Vector2d(70.0, 10.0));
  ASSERT_TRUE(app.flushFrame());
  tool.onMouseDown(app, Vector2d(40.0, 70.0), MouseModifiers{});
  tool.onMouseUp(app, Vector2d(40.0, 70.0));
  ASSERT_TRUE(app.flushFrame());

  // Mouse-down on the first anchor closes the contour, and KEEPING the button
  // down while dragging shapes the closing anchor's mirrored handles - the
  // closing segment becomes a cubic (serialized explicitly before the Z) and
  // the first segment curves with the mirrored outgoing handle. The session
  // finalizes on mouse-up.
  tool.onMouseDown(app, Vector2d(10.0, 10.0), MouseModifiers{});
  tool.onMouseMove(app, Vector2d(30.0, -10.0), /*buttonHeld=*/true);
  tool.onMouseUp(app, Vector2d(30.0, -10.0));
  ASSERT_TRUE(app.flushFrame());

  const std::string d(std::string_view(path().d()));
  EXPECT_THAT(d, ::testing::EndsWith("Z"));
  EXPECT_THAT(d, ::testing::StartsWith("M 10 10 C 30 -10 "))
      << "the mirrored outgoing handle must curve the first segment: " << d;
  EXPECT_THAT(d, ::testing::HasSubstr("C 40 70 -10 30 10 10 Z"))
      << "the closing segment must serialize as an explicit cubic into the start anchor: " << d;
  EXPECT_FALSE(tool.isDrafting()) << "close-drag finalizes on mouse-up";
}

TEST_F(PenToolTest, CommitOpenPathWhileDraggingNewestAnchorPersistsDragGeometry) {
  tool.onMouseDown(app, Vector2d(10.0, 10.0), MouseModifiers{});
  tool.onMouseUp(app, Vector2d(10.0, 10.0));
  ASSERT_TRUE(app.flushFrame());

  tool.onMouseDown(app, Vector2d(40.0, 10.0), MouseModifiers{});
  tool.onMouseMove(app, Vector2d(40.0, 30.0), /*buttonHeld=*/true);
  ASSERT_TRUE(tool.isDraggingAnchor());

  ASSERT_TRUE(tool.commitOpenPath(app));
  ASSERT_TRUE(app.flushFrame());

  EXPECT_EQ(path().d(), "M 10 10 C 10 10 40 -10 40 10");
  EXPECT_FALSE(tool.isDrafting());
  EXPECT_FALSE(tool.isDraggingAnchor());
}

TEST_F(PenToolTest, ClickOnDraftSegmentInsertsAnchor) {
  tool.onMouseDown(app, Vector2d(10.0, 10.0), MouseModifiers{});
  tool.onMouseUp(app, Vector2d(10.0, 10.0));
  ASSERT_TRUE(app.flushFrame());
  tool.onMouseDown(app, Vector2d(90.0, 10.0), MouseModifiers{});
  tool.onMouseUp(app, Vector2d(90.0, 10.0));
  ASSERT_TRUE(app.flushFrame());
  ASSERT_EQ(path().d(), "M 10 10 L 90 10");

  // Clicking ON the existing segment (within hit tolerance) inserts an anchor
  // at the hit point instead of appending a new trailing segment.
  tool.onMouseDown(app, Vector2d(50.0, 10.0), MouseModifiers{});
  tool.onMouseUp(app, Vector2d(50.0, 10.0));
  ASSERT_TRUE(app.flushFrame());

  EXPECT_EQ(path().d(), "M 10 10 L 50 10 L 90 10");
  EXPECT_TRUE(tool.isDrafting());
}

TEST_F(PenToolTest, ClickOnCommittedSelectedPathSegmentInsertsAnchor) {
  ASSERT_TRUE(app.loadFromString(
      R"(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
           <path id="p" d="M 0 0 L 40 0" fill="none" stroke="black"/>
         </svg>)"));
  auto selected = app.document().document().querySelector("#p");
  ASSERT_TRUE(selected.has_value());
  app.setSelection(*selected);

  // Clicking mid-segment (past the anchor hit tolerance) inserts an anchor
  // there as a self-contained point-edit session (one undo, not drafting
  // afterwards) instead of continuing the open path with an appended segment.
  tool.onMouseDown(app, Vector2d(20.0, 0.0), MouseModifiers{});
  tool.onMouseUp(app, Vector2d(20.0, 0.0));
  ASSERT_TRUE(app.flushFrame());

  EXPECT_EQ(selected->cast<svg::SVGPathElement>().d(), "M 0 0 L 20 0 L 40 0");
  EXPECT_FALSE(tool.isDrafting());
}

TEST_F(PenToolTest, CommandClickWithNonEditableSelectionDoesNotStartDraft) {
  struct Scenario {
    std::string_view svg;
    std::vector<std::string_view> selectionIds;
  };
  const std::array scenarios = {
      Scenario{
          .svg = R"(<svg xmlns="http://www.w3.org/2000/svg"><rect id="r"/></svg>)",
          .selectionIds = {"r"},
      },
      Scenario{
          .svg =
              R"(<svg xmlns="http://www.w3.org/2000/svg"><path id="p" d="M"/><rect id="r"/></svg>)",
          .selectionIds = {"p"},
      },
      Scenario{
          .svg =
              R"(<svg xmlns="http://www.w3.org/2000/svg"><path id="p" d=""/><rect id="r"/></svg>)",
          .selectionIds = {"p"},
      },
      Scenario{
          .svg =
              R"(<svg xmlns="http://www.w3.org/2000/svg"><path id="p" d="M 0 0 M 10 10"/><rect id="r"/></svg>)",
          .selectionIds = {"p"},
      },
      Scenario{
          .svg =
              R"(<svg xmlns="http://www.w3.org/2000/svg"><path id="p" d="M 0 0 L 10 0 Z L 20 0"/><rect id="r"/></svg>)",
          .selectionIds = {"p"},
      },
      Scenario{
          .svg =
              R"(<svg xmlns="http://www.w3.org/2000/svg"><path id="p" d="M 0 0 L 10 0"/><rect id="r"/></svg>)",
          .selectionIds = {"p", "r"},
      },
  };

  MouseModifiers command;
  command.command = true;
  for (const Scenario& scenario : scenarios) {
    ASSERT_TRUE(app.loadFromString(scenario.svg));
    std::vector<svg::SVGElement> selection;
    for (std::string_view id : scenario.selectionIds) {
      auto element = app.document().document().querySelector("#" + std::string(id));
      ASSERT_TRUE(element.has_value()) << id;
      selection.push_back(*element);
    }
    app.setSelection(std::move(selection));

    PenTool localTool;
    const std::string before(app.document().document().source());
    localTool.onMouseDown(app, Vector2d(50.0, 50.0), command);
    localTool.onMouseUp(app, Vector2d(50.0, 50.0));

    EXPECT_FALSE(localTool.isDrafting()) << scenario.svg;
    EXPECT_FALSE(app.flushFrame()) << scenario.svg;
    EXPECT_EQ(app.document().document().source(), before) << scenario.svg;
  }
}

TEST_F(PenToolTest, ClickOpenEndpointOfQuadraticPathResumesDrafting) {
  ASSERT_TRUE(app.loadFromString(
      R"(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
           <path id="q" d="M 0 0 Q 30 30 60 0" fill="none" stroke="black"/>
         </svg>)"));
  auto selected = app.document().document().querySelector("#q");
  ASSERT_TRUE(selected.has_value());
  app.setSelection(*selected);

  tool.onMouseDown(app, Vector2d(60.0, 0.0), MouseModifiers{});
  tool.onMouseUp(app, Vector2d(60.0, 0.0));

  EXPECT_FALSE(app.flushFrame());
  EXPECT_TRUE(tool.isDrafting());
  EXPECT_EQ(tool.activePathData(), "M 0 0 C 20 20 40 20 60 0");
}

TEST_F(PenToolTest, EditingCommittedSelectedPathDragsAnchor) {
  ASSERT_TRUE(app.loadFromString(kOpenPathSvg));
  auto selected = app.document().document().querySelector("#p");
  ASSERT_TRUE(selected.has_value());
  app.setSelection(*selected);

  // Drag the interior anchor (0,0)? - drag the first anchor (0,0) of the
  // committed path to (4,4). Editing a committed path is a self-contained
  // session: not drafting afterwards.
  tool.onMouseDown(app, Vector2d(0.0, 0.0), MouseModifiers{});
  ASSERT_TRUE(tool.isDraggingAnchor());
  tool.onMouseMove(app, Vector2d(4.0, 4.0), /*buttonHeld=*/true);
  tool.onMouseUp(app, Vector2d(4.0, 4.0));
  ASSERT_TRUE(app.flushFrame());

  EXPECT_EQ(selected->cast<svg::SVGPathElement>().d(), "M 4 4 L 10 0");
  EXPECT_FALSE(tool.isDrafting());
}

TEST_F(PenToolTest, EditingCommittedClosedPathPreservesClosure) {
  constexpr std::string_view kClosedPathSvg =
      R"(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
           <path id="c" d="M 10 10 L 40 10 L 40 40 Z" fill="none" stroke="black"/>
         </svg>)";
  ASSERT_TRUE(app.loadFromString(kClosedPathSvg));
  auto selected = app.document().document().querySelector("#c");
  ASSERT_TRUE(selected.has_value());
  app.setSelection(*selected);

  tool.onMouseDown(app, Vector2d(40.0, 40.0), MouseModifiers{});
  ASSERT_TRUE(tool.isDraggingAnchor());
  tool.onMouseMove(app, Vector2d(44.0, 44.0), /*buttonHeld=*/true);
  tool.onMouseUp(app, Vector2d(44.0, 44.0));
  ASSERT_TRUE(app.flushFrame());

  EXPECT_EQ(selected->cast<svg::SVGPathElement>().d(), "M 10 10 L 40 10 L 44 44 Z");
  EXPECT_FALSE(tool.isDrafting());
}

TEST_F(PenToolTest, InsertingOnSelectedCubicKeepsItsShape) {
  constexpr std::string_view kCurvePathData = "M 0 0 C 0 40 80 40 80 0";
  ASSERT_TRUE(app.loadFromString(
      R"(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
           <path id="p" d="M 0 0 C 0 40 80 40 80 0" fill="none" stroke="black"/>
         </svg>)"));
  auto selected = app.document().document().querySelector("#p");
  ASSERT_TRUE(selected.has_value());
  app.setSelection(*selected);

  // (40, 30) is the curve's midpoint, far from both anchors, so the click inserts an anchor.
  tool.onMouseDown(app, Vector2d(40.0, 30.0), MouseModifiers{});
  tool.onMouseUp(app, Vector2d(40.0, 30.0));
  ASSERT_TRUE(app.flushFrame());

  const std::string d(selected->cast<svg::SVGPathElement>().d());
  EXPECT_THAT(CubicPiecesOf(d), ::testing::SizeIs(2)) << d;
  EXPECT_THAT(d, TracesSameCurveAs(kCurvePathData, 1e-6));
}

TEST_F(PenToolTest, DraggingSelectedSingleCurveLoopKeepsItsCurve) {
  ASSERT_TRUE(app.loadFromString(
      R"(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
           <path id="p" d="M 0 0 C 10 0 10 10 0 0 Z" fill="none" stroke="black"/>
         </svg>)"));
  auto selected = app.document().document().querySelector("#p");
  ASSERT_TRUE(selected.has_value());
  app.setSelection(*selected);

  tool.onMouseDown(app, Vector2d(0.0, 0.0), MouseModifiers{});
  ASSERT_TRUE(tool.isDraggingAnchor());
  tool.onMouseMove(app, Vector2d(4.0, 4.0), /*buttonHeld=*/true);
  tool.onMouseUp(app, Vector2d(4.0, 4.0));
  ASSERT_TRUE(app.flushFrame());

  // The loop's curve survives the edit instead of collapsing to a bare "M x y Z".
  const std::string d(selected->cast<svg::SVGPathElement>().d());
  EXPECT_THAT(d, ::testing::HasSubstr(" C "));
  EXPECT_THAT(d, ::testing::EndsWith(" Z"));
}

TEST_F(PenToolTest, CommandClickNeverPlacesAnchor) {
  tool.onMouseDown(app, Vector2d(10.0, 10.0), MouseModifiers{});
  tool.onMouseUp(app, Vector2d(10.0, 10.0));
  ASSERT_TRUE(app.flushFrame());

  // Cmd/Ctrl-click on empty canvas while drafting: no anchor is placed.
  MouseModifiers command;
  command.command = true;
  tool.onMouseDown(app, Vector2d(60.0, 60.0), command);
  tool.onMouseUp(app, Vector2d(60.0, 60.0));
  EXPECT_FALSE(app.flushFrame());

  EXPECT_EQ(tool.activePathData(), "M 10 10");
}

TEST_F(PenToolTest, ClickOpenEndpointResumesDrafting) {
  ASSERT_TRUE(app.loadFromString(kOpenPathSvg));
  auto selected = app.document().document().querySelector("#p");
  ASSERT_TRUE(selected.has_value());
  app.setSelection(*selected);

  // Click (no drag) exactly on the open endpoint (10,0): drafting resumes
  // without appending an anchor.
  tool.onMouseDown(app, Vector2d(10.0, 0.0), MouseModifiers{});
  tool.onMouseUp(app, Vector2d(10.0, 0.0));
  EXPECT_FALSE(app.flushFrame());
  EXPECT_TRUE(tool.isDrafting());

  // The next click appends from that endpoint.
  tool.onMouseDown(app, Vector2d(30.0, 0.0), MouseModifiers{});
  ASSERT_TRUE(app.flushFrame());
  EXPECT_EQ(selected->cast<svg::SVGPathElement>().d(), "M 0 0 L 10 0 L 30 0");
}

TEST_F(PenToolTest, ShiftConstrainsDiagonalSegment) {
  tool.onMouseDown(app, Vector2d(10.0, 10.0), MouseModifiers{});
  ASSERT_TRUE(app.flushFrame());

  // (38,32) is closest to the +45-degree diagonal from (10,10); the projected
  // point lands on the diagonal at (35,35).
  MouseModifiers modifiers;
  modifiers.shift = true;
  tool.onMouseDown(app, Vector2d(38.0, 32.0), modifiers);
  ASSERT_TRUE(app.flushFrame());

  EXPECT_EQ(path().d(), "M 10 10 L 35 35");
}

TEST_F(PenToolTest, ClickNearStartClosesPath) {
  tool.onMouseDown(app, Vector2d(10.0, 10.0), MouseModifiers{});
  ASSERT_TRUE(app.flushFrame());
  tool.onMouseDown(app, Vector2d(40.0, 10.0), MouseModifiers{});
  ASSERT_TRUE(app.flushFrame());
  tool.onMouseDown(app, Vector2d(40.0, 40.0), MouseModifiers{});
  ASSERT_TRUE(app.flushFrame());

  MouseModifiers modifiers;
  modifiers.pixelsPerDocUnit = 1.0;
  tool.onMouseDown(app, Vector2d(11.0, 10.0), modifiers);
  tool.onMouseUp(app, Vector2d(11.0, 10.0));
  ASSERT_TRUE(app.flushFrame());

  EXPECT_EQ(path().d(), "M 10 10 L 40 10 L 40 40 Z");
  EXPECT_FALSE(tool.isDrafting());
}

// A committed path stays selected, but the next pen click away from its open
// endpoint must start a fresh path, and clicking that new path's first anchor
// must close it. Continuing the committed path from an arbitrary click joined
// two separate shapes with a long connecting segment and left the "close"
// click as just another appended point.
TEST_F(PenToolTest, ClickAfterCommitStartsNewPathThatClosesOnItsFirstAnchor) {
  MouseModifiers modifiers;
  modifiers.pixelsPerDocUnit = 1.0;
  const auto click = [&](const Vector2d& point) {
    tool.onMouseDown(app, point, modifiers);
    tool.onMouseUp(app, point);
    ASSERT_TRUE(app.flushFrame());
  };

  for (const Vector2d& point :
       {Vector2d(20.0, 170.0), Vector2d(60.0, 140.0), Vector2d(90.0, 170.0)}) {
    ASSERT_NO_FATAL_FAILURE(click(point));
  }
  ASSERT_TRUE(tool.commitOpenPath(app));
  ASSERT_TRUE(app.flushFrame());
  ASSERT_FALSE(tool.isDrafting());
  ASSERT_THAT(app.selectedElements(), testing::SizeIs(1));
  const svg::SVGElement firstPath = app.selectedElements().front();

  for (const Vector2d& point :
       {Vector2d(150.0, 170.0), Vector2d(190.0, 140.0), Vector2d(230.0, 170.0)}) {
    ASSERT_NO_FATAL_FAILURE(click(point));
  }
  EXPECT_TRUE(tool.wouldCloseAt(Vector2d(150.0, 170.0), modifiers))
      << "hovering the new path's first anchor must offer to close it";
  EXPECT_THAT(tool.hoverIntentAt(app, Vector2d(150.0, 170.0), modifiers),
              testing::Eq(PenHoverIntent::ClosePath))
      << "the pen cursor over the new path's first anchor must show the close badge";
  ASSERT_NO_FATAL_FAILURE(click(Vector2d(150.0, 170.0)));
  EXPECT_FALSE(tool.isDrafting());

  std::vector<std::string> pathData;
  for (std::optional<svg::SVGElement> child = app.document().document().svgElement().firstChild();
       child.has_value(); child = child->nextSibling()) {
    if (child->isa<svg::SVGPathElement>()) {
      pathData.emplace_back(std::string_view(child->cast<svg::SVGPathElement>().d()));
    }
  }
  EXPECT_THAT(pathData, testing::ElementsAre("M 20 170 L 60 140 L 90 170",
                                             "M 150 170 L 190 140 L 230 170 Z"));
  EXPECT_THAT(std::string_view(firstPath.cast<svg::SVGPathElement>().d()),
              testing::Eq("M 20 170 L 60 140 L 90 170"));
}

TEST_F(PenToolTest, ShiftConstrainsNextSegment) {
  tool.onMouseDown(app, Vector2d(10.0, 10.0), MouseModifiers{});
  ASSERT_TRUE(app.flushFrame());

  MouseModifiers modifiers;
  modifiers.shift = true;
  tool.onMouseDown(app, Vector2d(40.0, 18.0), modifiers);
  ASSERT_TRUE(app.flushFrame());

  EXPECT_EQ(path().d(), "M 10 10 L 40 10");
}

TEST_F(PenToolTest, PreviewSegmentPathCoversLineCurveShiftAndCloseAffordance) {
  EXPECT_FALSE(tool.previewSegmentPath(Vector2d(20.0, 20.0), MouseModifiers{}).has_value());
  EXPECT_FALSE(tool.wouldCloseAt(Vector2d(10.0, 10.0), MouseModifiers{}));

  tool.onMouseDown(app, Vector2d(10.0, 10.0), MouseModifiers{});
  EXPECT_FALSE(tool.previewSegmentPath(Vector2d(20.0, 20.0), MouseModifiers{}).has_value());
  tool.onMouseUp(app, Vector2d(10.0, 10.0));
  ASSERT_TRUE(app.flushFrame());

  std::optional<Path> linePreview = tool.previewSegmentPath(Vector2d(30.0, 10.0), MouseModifiers{});
  ASSERT_TRUE(linePreview.has_value());
  EXPECT_EQ(linePreview->toSVGPathData(), "M 10 10 L 30 10");

  MouseModifiers shift;
  shift.shift = true;
  std::optional<Path> shiftedPreview = tool.previewSegmentPath(Vector2d(38.0, 32.0), shift);
  ASSERT_TRUE(shiftedPreview.has_value());
  EXPECT_EQ(shiftedPreview->toSVGPathData(), "M 10 10 L 35 35");

  tool.onMouseDown(app, Vector2d(40.0, 10.0), MouseModifiers{});
  tool.onMouseUp(app, Vector2d(40.0, 10.0));
  ASSERT_TRUE(app.flushFrame());
  tool.onMouseDown(app, Vector2d(40.0, 40.0), MouseModifiers{});
  tool.onMouseUp(app, Vector2d(40.0, 40.0));
  ASSERT_TRUE(app.flushFrame());

  MouseModifiers closeModifiers;
  closeModifiers.pixelsPerDocUnit = 1.0;
  EXPECT_TRUE(tool.wouldCloseAt(Vector2d(11.0, 10.0), closeModifiers));
  std::optional<Path> closePreview = tool.previewSegmentPath(Vector2d(11.0, 10.0), closeModifiers);
  ASSERT_TRUE(closePreview.has_value());
  EXPECT_EQ(closePreview->toSVGPathData(), "M 40 40 L 10 10");

  EditorApp curvedApp;
  ASSERT_TRUE(curvedApp.loadFromString(kEmptySvg));
  PenTool curvedTool;
  curvedTool.onMouseDown(curvedApp, Vector2d(10.0, 10.0), MouseModifiers{});
  curvedTool.onMouseMove(curvedApp, Vector2d(20.0, 10.0), /*buttonHeld=*/true);
  curvedTool.onMouseUp(curvedApp, Vector2d(20.0, 10.0));
  ASSERT_TRUE(curvedApp.flushFrame());

  std::optional<Path> curvePreview =
      curvedTool.previewSegmentPath(Vector2d(30.0, 20.0), MouseModifiers{});
  ASSERT_TRUE(curvePreview.has_value());
  ASSERT_EQ(curvePreview->commands().size(), 2u);
  EXPECT_EQ(curvePreview->commands()[1].verb, Path::Verb::CurveTo);
  EXPECT_EQ(curvePreview->toSVGPathData(), "M 10 10 C 20 10 30 20 30 20");
}

TEST_F(PenToolTest, ClickAwayFromSelectedOpenPathStartsNewPath) {
  ASSERT_TRUE(app.loadFromString(kOpenPathSvg));
  auto selected = app.document().document().querySelector("#p");
  ASSERT_TRUE(selected.has_value());
  app.setSelection(*selected);

  // (10,10) misses the selected path's anchors and segment, so the click
  // starts a new path instead of extending the selected one.
  tool.onMouseDown(app, Vector2d(10.0, 10.0), MouseModifiers{});
  tool.onMouseUp(app, Vector2d(10.0, 10.0));
  ASSERT_TRUE(app.flushFrame());

  EXPECT_THAT(std::string_view(selected->cast<svg::SVGPathElement>().d()),
              testing::Eq("M 0 0 L 10 0"));
  ASSERT_THAT(app.selectedElements(), testing::SizeIs(1));
  EXPECT_THAT(app.selectedElements().front(), testing::Ne(*selected));
  EXPECT_THAT(std::string_view(app.selectedElements().front().cast<svg::SVGPathElement>().d()),
              testing::Eq("M 10 10"));
  EXPECT_TRUE(tool.isDrafting());
}

// Regression for the live-editor Pen crash: clicking the Pen tool while a
// `<path>` is selected aborted with
//   UTILS_RELEASE_ASSERT failed: documentHandle_->currentThreadHasAccess()
// because `PenTool::openStateForSelectedPath` read `SVGPathElement::d()` (raw
// ECS access through an SVGElement) without holding a ConcurrentDom read-access
// scope. The unit tests above never tripped it because a freshly loaded
// document is `ThreadingMode::SingleThreaded`, where `currentThreadHasAccess()`
// is always true. The live editor flips the document to
// `ThreadingMode::ConcurrentDom` on its first async render (see
// RenderWorker.cc), which is the state the user was in. This test reproduces
// the user's exact sequence - select a path, enter ConcurrentDom, Pen
// onMouseDown - so the guarded read is actually exercised.
TEST_F(PenToolTest, SelectedOpenPathContinuesUnderConcurrentDom) {
  ASSERT_TRUE(app.loadFromString(kOpenPathSvg));
  auto selected = app.document().document().querySelector("#p");
  ASSERT_TRUE(selected.has_value());
  app.setSelection(*selected);

  // Mirror the live editor: the document is in ConcurrentDom mode by the time
  // the user clicks (the render worker flips it on first render). The UI
  // thread holds no read/write access scope when a tool's onMouseDown fires.
  app.document().document().setThreadingMode(svg::ThreadingMode::ConcurrentDom);
  ASSERT_EQ(app.document().document().threadingMode(), svg::ThreadingMode::ConcurrentDom);

  // At c0e8c53f this aborts via the release assert inside SVGPathElement::d().
  // After the fix the selected-path read is wrapped in a read-access scope:
  // clicking the open endpoint resumes drafting, and the next click appends.
  tool.onMouseDown(app, Vector2d(10.0, 0.0), MouseModifiers{});
  tool.onMouseUp(app, Vector2d(10.0, 0.0));
  ASSERT_TRUE(tool.isDrafting());
  tool.onMouseDown(app, Vector2d(10.0, 10.0), MouseModifiers{});
  ASSERT_TRUE(app.flushFrame());

  // The test verifies the result the same way the live editor reads the selected
  // element under ConcurrentDom - through a scoped read-access guard (the
  // SelectTool / OverlayRenderer idiom). Reading `d()` raw here would itself trip
  // the ConcurrentDom release assert; the production crash is in the tool's
  // onMouseDown path above, which now runs to completion.
  const std::string resolvedPathData =
      selected->withReadAccess([&selected](svg::DocumentReadAccess&, EntityHandle) {
        return std::string(std::string_view(selected->cast<svg::SVGPathElement>().d()));
      });
  EXPECT_EQ(resolvedPathData, "M 0 0 L 10 0 L 10 10");
  EXPECT_TRUE(tool.isDrafting());
}

// Sibling of the regression above for the first-click-on-empty-canvas path.
// With nothing selected, `onMouseDown` falls through to `startNewPath`, which
// synchronously creates the `<path>`, writes its `d`/`fill`/`stroke`
// attributes, resolves the root `<svg>`, and inserts - all raw ECS
// reads/writes through SVGElement. Under ThreadingMode::ConcurrentDom (the
// live editor's steady state) those accesses abort via SVGElement's
// scoped-access release assert unless the tool holds a document write scope.
// startNewPath wraps the whole create/setAttribute/insert sequence in
// withWriteAccess to satisfy that guard.
TEST_F(PenToolTest, FirstClickStartsNewPathUnderConcurrentDom) {
  app.document().document().setThreadingMode(svg::ThreadingMode::ConcurrentDom);
  ASSERT_EQ(app.document().document().threadingMode(), svg::ThreadingMode::ConcurrentDom);

  // At base 667cf509 this aborts via the release assert inside
  // SVGPathElement::Create / setAttribute (raw ECS writes with no scope held).
  // After the fix startNewPath's write-scope wrapper lets it run to completion.
  tool.onMouseDown(app, Vector2d(10.0, 20.0), MouseModifiers{});
  ASSERT_TRUE(app.flushFrame());

  ASSERT_EQ(app.selectedElements().size(), 1u);
  // Verify the result through a scoped read guard, exactly as the live editor
  // reads the selected element under ConcurrentDom (raw `d()` here would itself
  // trip the release assert).
  const svg::SVGElement inserted = app.selectedElements().front();
  const std::string insertedPathData =
      inserted.withReadAccess([&inserted](svg::DocumentReadAccess&, EntityHandle) {
        return std::string(std::string_view(inserted.cast<svg::SVGPathElement>().d()));
      });
  EXPECT_EQ(insertedPathData, "M 10 20");
  EXPECT_TRUE(tool.isDrafting());
}

TEST_F(PenToolTest, GenericSourceDeltasMirrorPenChangesIntoTextPane) {
  TextEditor textEditor;
  textEditor.setText(kEmptySvg);
  textEditor.resetTextChanged();
  DocumentSyncController controller{std::string(kEmptySvg)};
  SelectTool selectTool;

  tool.onMouseDown(app, Vector2d(10.0, 20.0), MouseModifiers{});
  ASSERT_TRUE(app.flushFrame());
  controller.applyPendingWritebacks(app, selectTool, textEditor);

  EXPECT_EQ(textEditor.getText(), app.document().document().source());
  const std::size_t pathOffset = textEditor.getText().find(R"(<path d="M 10 20")");
  const std::size_t svgCloseOffset = textEditor.getText().find("</svg>");
  ASSERT_NE(pathOffset, std::string::npos);
  ASSERT_NE(svgCloseOffset, std::string::npos);
  EXPECT_LT(pathOffset, svgCloseOffset);

  tool.onMouseDown(app, Vector2d(30.0, 40.0), MouseModifiers{});
  ASSERT_TRUE(app.flushFrame());
  controller.applyPendingWritebacks(app, selectTool, textEditor);

  EXPECT_EQ(textEditor.getText(), app.document().document().source());
  EXPECT_NE(textEditor.getText().find(R"(d="M 10 20 L 30 40")"), std::string::npos);
}

TEST_F(PenToolTest, FirstClickInDirtyTextPaneStaysInsideCurrentSvgRoot) {
  constexpr std::string_view kSvgWithRect =
      R"(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100"><rect id="old"/></svg>)";
  constexpr std::string_view kDirtySvg =
      R"(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100"></svg>)";

  ASSERT_TRUE(app.loadFromString(kSvgWithRect));
  TextEditor textEditor;
  textEditor.setText(kDirtySvg);
  textEditor.resetTextChanged();
  ASSERT_EQ(textEditor.getText(), kDirtySvg);
  DocumentSyncController controller{std::string(kSvgWithRect)};
  SelectTool selectTool;

  tool.onMouseDown(app, Vector2d(10.0, 20.0), MouseModifiers{});
  ASSERT_TRUE(app.flushFrame());
  controller.applyPendingWritebacks(app, selectTool, textEditor);

  const std::string sourceText = textEditor.getText();
  const std::size_t pathOffset = sourceText.find(R"(<path d="M 10 20")");
  const std::size_t svgCloseOffset = sourceText.find("</svg>");
  ASSERT_NE(pathOffset, std::string::npos);
  ASSERT_NE(svgCloseOffset, std::string::npos);
  EXPECT_LT(pathOffset, svgCloseOffset) << sourceText;
  EXPECT_EQ(sourceText.find(R"(id="old")"), std::string::npos) << sourceText;

  ASSERT_TRUE(app.flushFrame());
  controller.applyPendingWritebacks(app, selectTool, textEditor);

  EXPECT_EQ(textEditor.getText(), app.document().document().source());
  EXPECT_FALSE(app.document().document().querySelector("#old").has_value());
  EXPECT_TRUE(app.document().document().querySelector("path").has_value());
}

TEST_F(PenToolTest, DirtyTextPaneWithTrailingRootLikeCommentKeepsPathInsideSvgRoot) {
  constexpr std::string_view kSvgWithRectAndTail =
      R"(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100"><rect id="old"/></svg>
<!-- saved root close marker: </svg> -->)";
  constexpr std::string_view kDirtySvgWithTail =
      R"(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100"></svg>
<!-- saved root close marker: </svg> -->)";

  ASSERT_TRUE(app.loadFromString(kSvgWithRectAndTail));
  TextEditor textEditor;
  textEditor.setText(kDirtySvgWithTail);
  textEditor.resetTextChanged();
  DocumentSyncController controller{std::string(kSvgWithRectAndTail)};
  SelectTool selectTool;

  tool.onMouseDown(app, Vector2d(10.0, 20.0), MouseModifiers{});
  ASSERT_TRUE(app.flushFrame());
  controller.applyPendingWritebacks(app, selectTool, textEditor);

  const std::string sourceText = textEditor.getText();
  const std::size_t pathOffset = sourceText.find(R"(<path d="M 10 20")");
  const std::size_t svgCloseOffset = sourceText.find("</svg>");
  ASSERT_NE(pathOffset, std::string::npos);
  ASSERT_NE(svgCloseOffset, std::string::npos);
  EXPECT_LT(pathOffset, svgCloseOffset) << sourceText;
  EXPECT_EQ(sourceText.find("<path", svgCloseOffset), std::string::npos) << sourceText;
}

// =============================================================================
// Faithful live-backend repro for the user-reported "Pen path inserted after
// </svg> so it never renders" GUI bug.
//
// The bare-EditorApp FinalizedPenPathStaysInsideSvgRootSource test above passes,
// yet the user re-confirmed the bug is live in the GUI. The difference is the
// per-frame source-pane mirror + writeback reparse the real editor runs every
// frame (EditorShell), which the bare-app test skips:
//
//   per frame: app.flushFrame()
//              controller.syncParseErrorMarkers(app, textEditor)
//              controller.applyPendingWritebacks(app, selectTool, textEditor)
//              controller.handleTextEdits(app, textEditor, deltaSeconds)
//
// applyPendingWritebacks mirrors the DOM's source deltas into the text-pane
// buffer; handleTextEdits then dispatches any divergence as a writeback reparse
// that swaps the document on the next flush. This harness mirrors that exact
// frame loop through a multi-click pen session + commitOpenPath finalize, then
// asserts the new <path> stays before the root </svg> AND is a renderable child
// of the root <svg>.
// =============================================================================
class PenToolLiveSyncTest : public ::testing::Test {
protected:
  void Load(std::string_view svg) {
    ASSERT_TRUE(app.loadFromString(svg));
    textEditor.setText(svg);
    textEditor.resetTextChanged();
    controller.emplace(std::string(svg));
  }

  // One faithful editor frame: drain the command queue, then run the source-sync
  // controller in the same order EditorShell does. A large deltaSeconds drains
  // the text-change debounce so any queued writeback reparse is dispatched
  // promptly (the GUI reaches the same state after the debounce idle window).
  void Frame() {
    app.flushFrame();
    controller->syncParseErrorMarkers(app, textEditor);
    controller->applyPendingWritebacks(app, selectTool, textEditor);
    controller->handleTextEdits(app, textEditor, /*deltaSeconds=*/1.0f);
  }

  // Run frames until the editor would be idle (bounded so a bug can't spin).
  void Settle() {
    for (int i = 0; i < 8; ++i) {
      Frame();
    }
  }

  svg::RendererBitmap RenderDocument() {
    svg::Renderer renderer;
    renderer.draw(app.document().document());
    return renderer.takeSnapshot();
  }

  EditorApp app;
  PenTool tool;
  TextEditor textEditor;
  SelectTool selectTool;
  std::optional<DocumentSyncController> controller;
};

TEST_F(PenToolLiveSyncTest, FinalizedPenPathRendersThroughLiveSourceSync) {
  Load(R"(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100"></svg>)");

  tool.onMouseDown(app, Vector2d(10.0, 20.0), MouseModifiers{});
  Frame();
  tool.onMouseDown(app, Vector2d(30.0, 40.0), MouseModifiers{});
  Frame();
  tool.onMouseDown(app, Vector2d(60.0, 70.0), MouseModifiers{});
  Frame();

  ASSERT_TRUE(tool.commitOpenPath(app));
  Settle();

  const std::string source(app.document().document().source());
  const std::size_t pathOffset = source.find("<path");
  const std::size_t svgCloseOffset = source.rfind("</svg>");
  ASSERT_NE(pathOffset, std::string::npos)
      << "the finalized pen path vanished from the document source:\n"
      << source;
  ASSERT_NE(svgCloseOffset, std::string::npos) << source;
  EXPECT_LT(pathOffset, svgCloseOffset)
      << "<path> was placed AFTER the root </svg> by the live source-sync path, "
         "so the shape never renders:\n"
      << source;
  EXPECT_EQ(source.find("<path", svgCloseOffset), std::string::npos)
      << "no <path> may appear after the root </svg>:\n"
      << source;

  auto livePath = app.document().document().querySelector("path");
  ASSERT_TRUE(livePath.has_value())
      << "the finalized pen path is missing from the live DOM (never renders):\n"
      << source;
  const auto liveParent = livePath->parentElement();
  ASSERT_TRUE(liveParent.has_value()) << source;
  EXPECT_EQ(*liveParent, app.document().document().svgElement())
      << "the pen path is not a child of the root <svg>, so it never renders:\n"
      << source;

  EXPECT_EQ(textEditor.getText(), source);
}

TEST_F(PenToolLiveSyncTest, FillChangeOnNewPathUpdatesRenderedPixels) {
  Load(R"(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100"></svg>)");
  app.setActiveFill("none");
  app.setActiveStroke("none");

  tool.onMouseDown(app, Vector2d(10.0, 10.0), MouseModifiers{});
  Frame();
  tool.onMouseDown(app, Vector2d(80.0, 10.0), MouseModifiers{});
  Frame();
  tool.onMouseDown(app, Vector2d(10.0, 80.0), MouseModifiers{});
  Frame();

  ASSERT_TRUE(tool.commitOpenPath(app));
  Settle();
  ASSERT_EQ(app.selectedElements().size(), 1u);

  const svg::RendererBitmap beforeFill = RenderDocument();
  ASSERT_FALSE(beforeFill.empty());
  const std::array<std::uint8_t, 4> beforePixel = PixelAt(beforeFill, 24, 24);
  ASSERT_THAT(beforePixel, svg::test::Alpha(::testing::Lt(16)))
      << "The repro starts with an unfilled, unstroked Pen-created triangle; pixel was "
      << testing::PrintToString(beforePixel);

  ASSERT_TRUE(app.setStylePropertyOnSelection("fill", "#ff0000"));
  Settle();

  const std::string source(app.document().document().source());
  EXPECT_NE(source.find("fill: #ff0000"), std::string::npos)
      << "The source pane update must include the selected path fill change:\n"
      << source;

  const svg::RendererBitmap afterFill = RenderDocument();
  ASSERT_FALSE(afterFill.empty());
  const std::array<std::uint8_t, 4> afterPixel = PixelAt(afterFill, 24, 24);
  EXPECT_THAT(afterPixel, svg::test::Rgba(::testing::Gt(200), ::testing::Lt(40), ::testing::Lt(40),
                                          ::testing::Gt(200)))
      << "Changing fill on a freshly-created Pen path must update rendered pixels, not only "
         "source text. Pixel was "
      << testing::PrintToString(afterPixel) << "\nsource:\n"
      << source;
}

TEST_F(PenToolLiveSyncTest, FillChangeOnClosedNewPathUpdatesRenderedPixels) {
  Load(R"(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100"></svg>)");
  app.setActiveFill("none");
  app.setActiveStroke("none");

  tool.onMouseDown(app, Vector2d(10.0, 10.0), MouseModifiers{});
  Frame();
  tool.onMouseDown(app, Vector2d(80.0, 10.0), MouseModifiers{});
  Frame();
  tool.onMouseDown(app, Vector2d(10.0, 80.0), MouseModifiers{});
  Frame();

  MouseModifiers closeModifiers;
  closeModifiers.pixelsPerDocUnit = 1.0;
  tool.onMouseDown(app, Vector2d(10.0, 10.0), closeModifiers);
  tool.onMouseUp(app, Vector2d(10.0, 10.0));
  Settle();
  ASSERT_FALSE(tool.isDrafting());
  ASSERT_EQ(app.selectedElements().size(), 1u);

  const svg::RendererBitmap beforeFill = RenderDocument();
  ASSERT_FALSE(beforeFill.empty());
  const std::array<std::uint8_t, 4> beforePixel = PixelAt(beforeFill, 24, 24);
  ASSERT_THAT(beforePixel, svg::test::Alpha(::testing::Lt(16)))
      << "The repro starts with an unfilled, unstroked closed Pen path; pixel was "
      << testing::PrintToString(beforePixel);

  ASSERT_TRUE(app.setStylePropertyOnSelection("fill", "#ff0000"));
  Settle();

  const std::string source(app.document().document().source());
  EXPECT_NE(source.find("fill: #ff0000"), std::string::npos)
      << "The source pane update must include the selected closed-path fill change:\n"
      << source;

  auto livePath = app.document().document().querySelector("path");
  ASSERT_TRUE(livePath.has_value()) << source;
  const auto liveParent = livePath->parentElement();
  ASSERT_TRUE(liveParent.has_value()) << source;
  EXPECT_EQ(*liveParent, app.document().document().svgElement())
      << "the closed pen path is not a child of the root <svg>, so it never renders:\n"
      << source;

  const svg::RendererBitmap afterFill = RenderDocument();
  ASSERT_FALSE(afterFill.empty());
  const std::array<std::uint8_t, 4> afterPixel = PixelAt(afterFill, 24, 24);
  EXPECT_THAT(afterPixel, svg::test::Rgba(::testing::Gt(200), ::testing::Lt(40), ::testing::Lt(40),
                                          ::testing::Gt(200)))
      << "Changing fill on a closed Pen-created path must update rendered pixels, not only source "
         "text. Pixel was "
      << testing::PrintToString(afterPixel) << "\nsource:\n"
      << source;
}

TEST_F(PenToolLiveSyncTest, FillChangeOnDraftPathUpdatesRenderedPixels) {
  Load(R"(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100"></svg>)");
  app.setActiveFill("none");
  app.setActiveStroke("none");

  tool.onMouseDown(app, Vector2d(10.0, 10.0), MouseModifiers{});
  Frame();
  tool.onMouseDown(app, Vector2d(80.0, 10.0), MouseModifiers{});
  Frame();
  tool.onMouseDown(app, Vector2d(10.0, 80.0), MouseModifiers{});
  Settle();
  ASSERT_TRUE(tool.isDrafting());
  ASSERT_EQ(app.selectedElements().size(), 1u);

  const svg::RendererBitmap beforeFill = RenderDocument();
  ASSERT_FALSE(beforeFill.empty());
  const std::array<std::uint8_t, 4> beforePixel = PixelAt(beforeFill, 24, 24);
  ASSERT_THAT(beforePixel, svg::test::Alpha(::testing::Lt(16)))
      << "The repro starts with an unfilled, unstroked Pen draft; pixel was "
      << testing::PrintToString(beforePixel);

  ASSERT_TRUE(app.setStylePropertyOnSelection("fill", "#ff0000"));
  Settle();

  const std::string source(app.document().document().source());
  EXPECT_NE(source.find("fill: #ff0000"), std::string::npos)
      << "The source pane update must include the selected draft path fill change:\n"
      << source;

  const svg::RendererBitmap afterFill = RenderDocument();
  ASSERT_FALSE(afterFill.empty());
  const std::array<std::uint8_t, 4> afterPixel = PixelAt(afterFill, 24, 24);
  EXPECT_THAT(afterPixel, svg::test::Rgba(::testing::Gt(200), ::testing::Lt(40), ::testing::Lt(40),
                                          ::testing::Gt(200)))
      << "Changing fill on a still-drafting Pen path must update rendered pixels, not only source "
         "text. Pixel was "
      << testing::PrintToString(afterPixel) << "\nsource:\n"
      << source;
}

// The pen cursor is only useful if it tells the user which gesture the next
// click is. Hovering an existing anchor of a selected committed path grabs and
// moves that anchor; it does not place a new point, and before this query
// existed the shell had no way to tell the two apart.
TEST_F(PenToolTest, HoverIntentOnCommittedPathAnchorIsDragAnchor) {
  ASSERT_TRUE(app.loadFromString(kOpenPathSvg));
  auto selected = app.document().document().querySelector("#p");
  ASSERT_TRUE(selected.has_value());
  app.setSelection(*selected);

  MouseModifiers hover;
  // The point-hit tolerance is a fixed screen distance, so zoom in far enough
  // that the midpoint of a 10-unit segment is outside both anchors' targets.
  hover.pixelsPerDocUnit = 4.0;

  // The committed path is "M 0 0 L 10 0".
  EXPECT_EQ(tool.hoverIntentAt(app, Vector2d(0.0, 0.0), hover), PenHoverIntent::DragAnchor)
      << "hovering the first anchor";
  EXPECT_EQ(tool.hoverIntentAt(app, Vector2d(10.0, 0.0), hover), PenHoverIntent::DragAnchor)
      << "hovering the last anchor";
  EXPECT_EQ(tool.hoverIntentAt(app, Vector2d(5.0, 0.0), hover), PenHoverIntent::InsertAnchor)
      << "hovering the segment between them";
  EXPECT_EQ(tool.hoverIntentAt(app, Vector2d(50.0, 50.0), hover), PenHoverIntent::PlaceAnchor)
      << "hovering empty canvas";
}

// The same distinction has to hold inside a live draft, where the anchors live
// on the tool rather than on a selected element.
TEST_F(PenToolTest, HoverIntentOnDraftAnchorsFollowsClickPrecedence) {
  MouseModifiers hover;
  hover.pixelsPerDocUnit = 1.0;

  EXPECT_EQ(tool.hoverIntentAt(app, Vector2d(10.0, 10.0), hover), PenHoverIntent::PlaceAnchor)
      << "no draft and no selection: a click starts a path";

  tool.onMouseDown(app, Vector2d(0.0, 0.0), hover);
  tool.onMouseUp(app, Vector2d(0.0, 0.0));
  tool.onMouseDown(app, Vector2d(40.0, 0.0), hover);
  tool.onMouseUp(app, Vector2d(40.0, 0.0));
  tool.onMouseDown(app, Vector2d(40.0, 40.0), hover);
  tool.onMouseUp(app, Vector2d(40.0, 40.0));
  ASSERT_TRUE(tool.isDrafting());

  EXPECT_EQ(tool.hoverIntentAt(app, Vector2d(40.0, 0.0), hover), PenHoverIntent::DragAnchor)
      << "hovering an already-placed draft anchor";
  EXPECT_EQ(tool.hoverIntentAt(app, Vector2d(0.0, 0.0), hover), PenHoverIntent::ClosePath)
      << "hovering the draft's first anchor closes the contour, which outranks dragging it";
  EXPECT_EQ(tool.hoverIntentAt(app, Vector2d(90.0, 90.0), hover), PenHoverIntent::PlaceAnchor)
      << "hovering empty canvas extends the draft";
}

/// Data of the transformed fixtures' open polyline path.
constexpr std::string_view kTransformedPathData = "M 0 0 L 10 0 L 10 10";
/// Data of the transformed fixtures' curve, whose first anchor has only an outgoing handle.
constexpr std::string_view kTransformedCurveData = "M 0 0 C 0 10 10 10 10 0";
/// Data of the transformed fixtures' compound path.
constexpr std::string_view kTransformedCompoundData = "M 0 0 L 10 0 M 0 20 L 10 20";

/// Where the transformed fixtures put the outer translate, rotate and uneven scale: on the path's
/// parent group, or on a `<use>` instance of a shared definition holding the path, which is edited
/// in place through that instance.
enum class ChainPlacement { ParentGroup, FocusedInstance };

/// A document whose `#p` path, with data \p d, rotates and scales unevenly itself and sits under
/// a translate, rotate and uneven scale placed by \p placement.
std::string TransformedPathSvg(std::string_view d, ChainPlacement placement) {
  const std::string path = R"svg(<path id="p" transform="rotate(-20) scale(1 3)" d=")svg" +
                           std::string(d) + R"svg(" fill="none" stroke="black"/>)svg";
  const std::string outerChain = "translate(100 50) rotate(30) scale(2 1)";
  const std::string placed =
      placement == ChainPlacement::ParentGroup
          ? R"svg(<g transform=")svg" + outerChain + R"svg(">)svg" + path + "</g>"
          : R"svg(<defs><g id="tile">)svg" + path +
                R"svg(</g></defs><use id="instance" href="#tile" transform=")svg" + outerChain +
                R"svg("/>)svg";
  return R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="200" height="200">)svg" + placed +
         "</svg>";
}

/// Maps the transformed fixtures' path coordinates into document coordinates, composed from the
/// fixture attributes independently of the editor.
Transform2d TransformedPathDocumentFromLocal() {
  constexpr double kRadiansPerDegree = MathConstants<double>::kPi / 180.0;
  return Transform2d::Scale(1.0, 3.0) * Transform2d::Rotate(-20.0 * kRadiansPerDegree) *
         Transform2d::Scale(2.0, 1.0) * Transform2d::Rotate(30.0 * kRadiansPerDegree) *
         Transform2d::Translate(100.0, 50.0);
}

/// Pen tests on a path whose ancestors and own `transform` rotate and scale it unevenly, or whose
/// shared definition is placed that way by the `<use>` instance it is edited through. Pointer
/// positions are given in path coordinates and mapped to the document, where the user sees them.
class PenTransformedPathTest : public PenToolTest,
                               public ::testing::WithParamInterface<ChainPlacement> {
protected:
  /// Load the fixture with path data \p d, focus its instance if it has one, and select `#p`.
  void LoadAndSelect(std::string_view d) {
    ASSERT_THAT(app.loadFromString(TransformedPathSvg(d, GetParam())), ::testing::IsTrue());
    svg::SVGDocument& document = app.document().document();
    if (GetParam() == ChainPlacement::FocusedInstance) {
      const std::optional<svg::SVGElement> instance = document.querySelector("#instance");
      ASSERT_THAT(instance, ::testing::Optional(::testing::_));
      ASSERT_THAT(app.enterUseEdit(*instance), ::testing::IsTrue());
    }
    const std::optional<svg::SVGElement> selected = document.querySelector("#p");
    ASSERT_THAT(selected, ::testing::Optional(::testing::_));
    ASSERT_THAT(selected->cast<svg::SVGGraphicsElement>().elementFromWorld() *
                    app.focusedInstanceFromSource(),
                TransformEq(TransformedPathDocumentFromLocal()))
        << "fixture transform does not match the document";
    app.setSelection(*selected);
    ASSERT_THAT(app.selectedElements(), ::testing::SizeIs(1));
  }

  /// Document position of the path-coordinate point (\p x, \p y).
  static Vector2d Doc(double x, double y) {
    return TransformedPathDocumentFromLocal().transformPosition(Vector2d(x, y));
  }

  /// Press at \p from, drag to \p to and release, all in document coordinates.
  void Drag(const Vector2d& from, const Vector2d& to,
            const MouseModifiers& modifiers = MouseModifiers{}) {
    tool.onMouseDown(app, from, modifiers);
    tool.onMouseMove(app, to, /*buttonHeld=*/true, modifiers);
    tool.onMouseUp(app, to);
  }
};

TEST_P(PenTransformedPathTest, AnchorDragMovesTheAnchorUnderThePointer) {
  ASSERT_NO_FATAL_FAILURE(LoadAndSelect(kTransformedPathData));
  const std::size_t history = app.undoTimeline().entryCount();

  Drag(Doc(10, 0), Doc(14, 2));
  ASSERT_THAT(app.flushFrame(), ::testing::IsTrue());

  const std::string d(path().d());
  EXPECT_THAT(CubicPiecesOf(d), ::testing::SizeIs(2)) << d;
  EXPECT_THAT(d, TracesSameCurveAs("M 0 0 L 14 2 L 10 10", 1e-9));
  EXPECT_THAT(app.undoTimeline().entryCount(), ::testing::Eq(history + 1));
  EXPECT_THAT(tool.isDrafting(), ::testing::IsFalse());

  app.undo();
  (void)app.flushFrame();
  EXPECT_THAT(std::string(path().d()), ::testing::Eq("M 0 0 L 10 0 L 10 10"));
}

TEST_P(PenTransformedPathTest, HandleDragFollowsThePointer) {
  ASSERT_NO_FATAL_FAILURE(LoadAndSelect(kTransformedCurveData));
  const std::size_t history = app.undoTimeline().entryCount();

  Drag(Doc(0, 10), Doc(4, 12));
  ASSERT_THAT(app.flushFrame(), ::testing::IsTrue());

  EXPECT_THAT(std::string(path().d()), TracesSameCurveAs("M 0 0 C 4 12 10 10 10 0", 1e-9));
  EXPECT_THAT(app.undoTimeline().entryCount(), ::testing::Eq(history + 1));
}

TEST_P(PenTransformedPathTest, SegmentClickInsertsAnchorOnTheVisibleSegment) {
  ASSERT_NO_FATAL_FAILURE(LoadAndSelect(kTransformedPathData));
  const std::size_t history = app.undoTimeline().entryCount();

  tool.onMouseDown(app, Doc(10, 5), MouseModifiers{});
  tool.onMouseUp(app, Doc(10, 5));
  ASSERT_THAT(app.flushFrame(), ::testing::IsTrue());

  const std::string d(path().d());
  EXPECT_THAT(CubicPiecesOf(d), ::testing::SizeIs(3)) << d;
  // The curve comparison samples nearest points numerically, so allow its own error.
  EXPECT_THAT(d, TracesSameCurveAs("M 0 0 L 10 0 L 10 10", 1e-4));
  EXPECT_THAT(app.undoTimeline().entryCount(), ::testing::Eq(history + 1));
}

TEST_P(PenTransformedPathTest, HoverIntentUsesScreenToleranceAroundTheVisibleAnchor) {
  ASSERT_NO_FATAL_FAILURE(LoadAndSelect(kTransformedPathData));
  MouseModifiers hover;
  hover.pixelsPerDocUnit = 1.0;

  EXPECT_THAT(tool.hoverIntentAt(app, Doc(10, 0), hover), ::testing::Eq(PenHoverIntent::DragAnchor))
      << "on the anchor";
  EXPECT_THAT(tool.hoverIntentAt(app, Doc(10, 0) + Vector2d(0, 5), hover),
              ::testing::Eq(PenHoverIntent::DragAnchor))
      << "5 screen pixels from the anchor";
  EXPECT_THAT(tool.hoverIntentAt(app, Doc(10, 5), hover),
              ::testing::Eq(PenHoverIntent::InsertAnchor))
      << "on the middle of a segment";
  EXPECT_THAT(tool.hoverIntentAt(app, Doc(30, 30), hover),
              ::testing::Eq(PenHoverIntent::PlaceAnchor))
      << "away from the path";

  hover.pixelsPerDocUnit = 4.0;
  EXPECT_THAT(tool.hoverIntentAt(app, Doc(10, 0) + Vector2d(0, 5), hover),
              ::testing::Ne(PenHoverIntent::DragAnchor))
      << "5 document units is 20 screen pixels at 4x zoom";
}

TEST_P(PenTransformedPathTest, ResumedPathAppendsAnchorsUnderThePointer) {
  ASSERT_NO_FATAL_FAILURE(LoadAndSelect(kTransformedPathData));

  tool.onMouseDown(app, Doc(10, 10), MouseModifiers{});
  tool.onMouseUp(app, Doc(10, 10));
  ASSERT_THAT(tool.isDrafting(), ::testing::IsTrue());

  const std::optional<Path> rubberBand = tool.previewSegmentPath(Doc(20, 10), MouseModifiers{});
  ASSERT_THAT(rubberBand, ::testing::Optional(::testing::_));
  EXPECT_THAT(rubberBand->points(),
              ::testing::ElementsAre(Vector2Near(Doc(10, 10).x, Doc(10, 10).y),
                                     Vector2Near(Doc(20, 10).x, Doc(20, 10).y)))
      << "the rubber band is drawn in document coordinates";

  tool.onMouseDown(app, Doc(20, 10), MouseModifiers{});
  tool.onMouseUp(app, Doc(20, 10));
  ASSERT_THAT(tool.commitOpenPath(app), ::testing::IsTrue());
  ASSERT_THAT(app.flushFrame(), ::testing::IsTrue());

  EXPECT_THAT(std::string(path().d()), TracesSameCurveAs("M 0 0 L 10 0 L 10 10 L 20 10", 1e-9));
}

TEST_P(PenTransformedPathTest, ShiftAnchorDragConstrainsTheMoveOnScreen) {
  ASSERT_NO_FATAL_FAILURE(LoadAndSelect(kTransformedPathData));
  const Vector2d start = Doc(10, 0);
  MouseModifiers shift;
  shift.shift = true;

  // Nearly horizontal on screen: Shift snaps the move onto the screen's horizontal axis, which
  // is neither local axis under this transform chain.
  Drag(start, start + Vector2d(20, 3), shift);
  ASSERT_THAT(app.flushFrame(), ::testing::IsTrue());

  const std::optional<EditablePath> edited = EditablePath::Parse(std::string_view(path().d()));
  ASSERT_THAT(edited, ::testing::Optional(::testing::_));
  const Vector2d moved = TransformedPathDocumentFromLocal().transformPosition(
      edited->anchor(EditableAnchorRef{.subpath = 0, .anchor = 1}).point);
  EXPECT_THAT(moved, Vector2Near(start.x + 20.0, start.y));
}

/// The anchor at \p ref of the path data \p d, mapped into document space.
Vector2d DocumentAnchor(std::string_view d, const EditableAnchorRef& ref) {
  const std::optional<EditablePath> parsed = EditablePath::Parse(d);
  EXPECT_THAT(parsed, ::testing::Optional(::testing::_)) << d;
  return parsed.has_value()
             ? TransformedPathDocumentFromLocal().transformPosition(parsed->anchor(ref).point)
             : Vector2d::Zero();
}

TEST_P(PenTransformedPathTest, ShiftHandleDragConstrainsTheHandleOnScreen) {
  ASSERT_NO_FATAL_FAILURE(LoadAndSelect(kTransformedCurveData));
  const Vector2d anchor = Doc(0, 0);
  MouseModifiers shift;
  shift.shift = true;

  Drag(Doc(0, 10), anchor + Vector2d(20, 3), shift);
  ASSERT_THAT(app.flushFrame(), ::testing::IsTrue());

  const std::optional<EditablePath> edited = EditablePath::Parse(std::string_view(path().d()));
  ASSERT_THAT(edited, ::testing::Optional(::testing::_));
  const std::optional<Vector2d> handle =
      edited->anchor(EditableAnchorRef{.subpath = 0, .anchor = 0}).outHandle;
  ASSERT_THAT(handle, ::testing::Optional(::testing::_));
  EXPECT_THAT(TransformedPathDocumentFromLocal().transformPosition(*handle),
              Vector2Near(anchor.x + 20.0, anchor.y))
      << "Shift snaps the handle onto the screen's horizontal axis through its anchor";
}

TEST_P(PenTransformedPathTest, NewAnchorHandlesFollowThePointer) {
  ASSERT_NO_FATAL_FAILURE(LoadAndSelect(kTransformedPathData));
  tool.onMouseDown(app, Doc(10, 10), MouseModifiers{});
  tool.onMouseUp(app, Doc(10, 10));
  ASSERT_THAT(tool.isDrafting(), ::testing::IsTrue());

  const Vector2d placed = Doc(20, 10);
  Drag(placed, placed + Vector2d(6, -4));
  ASSERT_THAT(tool.commitOpenPath(app), ::testing::IsTrue());
  ASSERT_THAT(app.flushFrame(), ::testing::IsTrue());

  const std::optional<EditablePath> edited = EditablePath::Parse(std::string_view(path().d()));
  ASSERT_THAT(edited, ::testing::Optional(::testing::_));
  const EditableAnchor& last = edited->anchor(EditableAnchorRef{.subpath = 0, .anchor = 3});
  const Transform2d documentFromLocal = TransformedPathDocumentFromLocal();
  EXPECT_THAT(documentFromLocal.transformPosition(last.point), Vector2Near(placed.x, placed.y));
  ASSERT_THAT(last.inHandle, ::testing::Optional(::testing::_));
  EXPECT_THAT(documentFromLocal.transformPosition(*last.inHandle),
              Vector2Near(placed.x - 6.0, placed.y + 4.0))
      << "the incoming handle mirrors the dragged outgoing handle on screen";
}

TEST_P(PenTransformedPathTest, ClickingTheStartClosesAResumedPath) {
  ASSERT_NO_FATAL_FAILURE(LoadAndSelect(kTransformedPathData));
  const std::size_t history = app.undoTimeline().entryCount();
  tool.onMouseDown(app, Doc(10, 10), MouseModifiers{});
  tool.onMouseUp(app, Doc(10, 10));
  tool.onMouseDown(app, Doc(0, 10), MouseModifiers{});
  tool.onMouseUp(app, Doc(0, 10));
  tool.onMouseDown(app, Doc(0, 0), MouseModifiers{});
  tool.onMouseUp(app, Doc(0, 0));
  ASSERT_THAT(app.flushFrame(), ::testing::IsTrue());

  EXPECT_THAT(tool.isDrafting(), ::testing::IsFalse());
  EXPECT_THAT(std::string(path().d()), TracesSameCurveAs("M 0 0 L 10 0 L 10 10 L 0 10 Z", 1e-9));
  EXPECT_THAT(app.undoTimeline().entryCount(), ::testing::Eq(history + 1));
}

TEST_P(PenTransformedPathTest, CompoundPathEditsOnlyTheHitSubpath) {
  ASSERT_NO_FATAL_FAILURE(LoadAndSelect(kTransformedCompoundData));

  Drag(Doc(10, 20), Doc(14, 22));
  ASSERT_THAT(app.flushFrame(), ::testing::IsTrue());

  const std::string d(path().d());
  EXPECT_THAT(d, ::testing::StartsWith("M 0 0 L 10 0 M 0 20 L "))
      << "the first subpath is as authored";
  EXPECT_THAT(DocumentAnchor(d, EditableAnchorRef{.subpath = 1, .anchor = 1}),
              Vector2Near(Doc(14, 22).x, Doc(14, 22).y));
}

INSTANTIATE_TEST_SUITE_P(ChainPlacements, PenTransformedPathTest,
                         ::testing::Values(ChainPlacement::ParentGroup,
                                           ChainPlacement::FocusedInstance),
                         [](const ::testing::TestParamInfo<ChainPlacement>& info) {
                           return info.param == ChainPlacement::ParentGroup ? "ParentGroup"
                                                                            : "FocusedInstance";
                         });

/// A `<use>` placement for the focused-instance drawing tests.
struct InstancePlacement {
  std::string_view name;           //!< Test name suffix.
  std::string_view transform;      //!< The instance's `transform` attribute.
  Transform2d instanceFromSource;  //!< The same placement, composed independently of the editor.
};

/// Pen tests that draw into a shared definition through a focused `<use>` instance.
class PenFocusedInstanceTest : public PenToolTest,
                               public ::testing::WithParamInterface<InstancePlacement> {
protected:
  void SetUp() override {
    const std::string svg =
        R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="200" height="200">)svg"
        R"svg(<defs><g id="tile"><rect width="5" height="5"/></g></defs>)svg"
        R"svg(<use id="instance" href="#tile" transform=")svg" +
        std::string(GetParam().transform) + R"svg("/></svg>)svg";
    ASSERT_THAT(app.loadFromString(svg), ::testing::IsTrue());
    ASSERT_THAT(app.enterUseEdit(element("#instance")), ::testing::IsTrue());
  }

  svg::SVGElement element(std::string_view selector) {
    const std::optional<svg::SVGElement> found = app.document().document().querySelector(selector);
    EXPECT_THAT(found, ::testing::Optional(::testing::_)) << selector;
    return *found;
  }

  /// Canvas position of the definition point (\p x, \p y), drawn through the instance.
  static Vector2d Doc(double x, double y) {
    return GetParam().instanceFromSource.transformPosition(Vector2d(x, y));
  }

  void Click(const Vector2d& point, const MouseModifiers& modifiers = MouseModifiers{}) {
    tool.onMouseDown(app, point, modifiers);
    tool.onMouseUp(app, point);
    (void)app.flushFrame();
  }

  /// The `d` of every path in the shared definition, in document order.
  std::vector<std::string> DefinitionPathData() {
    std::vector<std::string> result;
    for (std::optional<svg::SVGElement> child = element("#tile").firstChild(); child.has_value();
         child = child->nextSibling()) {
      if (child->isa<svg::SVGPathElement>()) {
        result.emplace_back(child->cast<svg::SVGPathElement>().d());
      }
    }
    return result;
  }
};

// A path drawn through the instance, committed and then reopened is edited where it is drawn:
// clicking its visible endpoint resumes it rather than starting a second path, and an anchor drag
// moves the anchor under the pointer.
TEST_P(PenFocusedInstanceTest, ReopenedPathIsEditedWhereTheInstanceDrawsIt) {
  Click(Doc(20, 20));
  Click(Doc(40, 20));
  ASSERT_THAT(tool.commitOpenPath(app), ::testing::IsTrue());
  ASSERT_THAT(app.flushFrame(), ::testing::IsTrue());
  ASSERT_THAT(DefinitionPathData(),
              ::testing::ElementsAre(TracesSameCurveAs("M 20 20 L 40 20", 1e-9)))
      << "the new path is written in the definition's coordinates";
  const std::size_t history = app.undoTimeline().entryCount();

  Click(Doc(40, 20));
  EXPECT_THAT(tool.isDrafting(), ::testing::IsTrue());
  Click(Doc(40, 40));
  ASSERT_THAT(tool.commitOpenPath(app), ::testing::IsTrue());
  ASSERT_THAT(app.flushFrame(), ::testing::IsTrue());
  EXPECT_THAT(DefinitionPathData(),
              ::testing::ElementsAre(TracesSameCurveAs("M 20 20 L 40 20 L 40 40", 1e-9)))
      << "the visible endpoint resumes the drawn path";

  tool.onMouseDown(app, Doc(20, 20), MouseModifiers{.command = true});
  ASSERT_THAT(tool.isDraggingAnchor(), ::testing::IsTrue());
  tool.onMouseMove(app, Doc(25, 30), /*buttonHeld=*/true, MouseModifiers{});
  tool.onMouseUp(app, Doc(25, 30));
  ASSERT_THAT(app.flushFrame(), ::testing::IsTrue());
  EXPECT_THAT(DefinitionPathData(),
              ::testing::ElementsAre(TracesSameCurveAs("M 25 30 L 40 20 L 40 40", 1e-9)));
  EXPECT_THAT(app.undoTimeline().entryCount(), ::testing::Eq(history + 2))
      << "the resume and the drag";
}

// Leaving the instance drops its placement: selected outside the instance, the definition's path
// is hit at its own document coordinates, not where the instance drew it.
TEST_P(PenFocusedInstanceTest, LeavingTheInstanceDropsItsPlacement) {
  Click(Doc(20, 20));
  Click(Doc(40, 20));
  ASSERT_THAT(tool.commitOpenPath(app), ::testing::IsTrue());
  ASSERT_THAT(app.flushFrame(), ::testing::IsTrue());
  MouseModifiers hover;
  hover.pixelsPerDocUnit = 1.0;
  ASSERT_THAT(tool.hoverIntentAt(app, Doc(40, 20), hover),
              ::testing::Eq(PenHoverIntent::DragAnchor));

  ASSERT_THAT(app.exitGroupEdit(), ::testing::IsTrue());
  app.setSelection(element("#tile > path"));
  ASSERT_THAT(app.selectedElements(), ::testing::SizeIs(1));
  EXPECT_THAT(tool.hoverIntentAt(app, Doc(40, 20), hover),
              ::testing::Ne(PenHoverIntent::DragAnchor));
  EXPECT_THAT(tool.hoverIntentAt(app, Vector2d(40, 20), hover),
              ::testing::Eq(PenHoverIntent::DragAnchor));
}

INSTANTIATE_TEST_SUITE_P(
    Placements, PenFocusedInstanceTest,
    ::testing::Values(
        InstancePlacement{.name = "Translated",
                          .transform = "translate(60 30)",
                          .instanceFromSource = Transform2d::Translate(60.0, 30.0)},
        InstancePlacement{
            .name = "RotatedAndScaled",
            .transform = "translate(100 50) rotate(30) scale(2 1)",
            .instanceFromSource = Transform2d::Scale(2.0, 1.0) *
                                  Transform2d::Rotate(30.0 * MathConstants<double>::kPi / 180.0) *
                                  Transform2d::Translate(100.0, 50.0)}),
    [](const ::testing::TestParamInfo<InstancePlacement>& info) {
      return std::string(info.param.name);
    });

/// Pen tests on a path under an arbitrary chain read back from the document.
class PenTransformChainTest : public PenToolTest {
protected:
  /// Load \p svg, select its `#p` path and remember its document-from-local transform.
  void LoadAndSelect(std::string_view svg) {
    ASSERT_THAT(app.loadFromString(svg), ::testing::IsTrue());
    const std::optional<svg::SVGElement> selected = app.document().document().querySelector("#p");
    ASSERT_THAT(selected, ::testing::Optional(::testing::_));
    documentFromLocal_ = selected->cast<svg::SVGGraphicsElement>().elementFromWorld();
    app.setSelection(*selected);
  }

  Transform2d documentFromLocal_;
};

TEST_F(PenTransformChainTest, NestedViewBoxMapsEditsUnderThePointer) {
  ASSERT_NO_FATAL_FAILURE(LoadAndSelect(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="200" height="200">
              <svg x="20" y="10" width="100" height="50" viewBox="0 0 50 25">
                <path id="p" d="M 0 0 L 10 0 L 10 10" fill="none" stroke="black"/>
              </svg>
            </svg>)svg"));
  ASSERT_THAT(documentFromLocal_,
              TransformEq(Transform2d::Scale(2.0) * Transform2d::Translate(20.0, 10.0)));

  const Vector2d from = documentFromLocal_.transformPosition(Vector2d(10, 0));
  const Vector2d to = documentFromLocal_.transformPosition(Vector2d(14, 2));
  tool.onMouseDown(app, from, MouseModifiers{});
  tool.onMouseMove(app, to, /*buttonHeld=*/true);
  tool.onMouseUp(app, to);
  ASSERT_THAT(app.flushFrame(), ::testing::IsTrue());

  EXPECT_THAT(std::string(path().d()), TracesSameCurveAs("M 0 0 L 14 2 L 10 10", 1e-9));
}

TEST_F(PenTransformChainTest, NonInvertibleChainIsNotEditable) {
  ASSERT_NO_FATAL_FAILURE(LoadAndSelect(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="200" height="200">
              <path id="p" transform="scale(0)" d="M 0 0 L 10 0" fill="none" stroke="black"/>
            </svg>)svg"));

  EXPECT_THAT(tool.hoverIntentAt(app, Vector2d(0, 0), MouseModifiers{}),
              ::testing::Eq(PenHoverIntent::PlaceAnchor))
      << "every anchor collapses onto the origin, so none can be grabbed";
  tool.onMouseDown(app, Vector2d(0, 0), MouseModifiers{});
  tool.onMouseUp(app, Vector2d(0, 0));
  (void)app.flushFrame();
  const std::optional<svg::SVGElement> original = app.document().document().querySelector("#p");
  ASSERT_THAT(original, ::testing::Optional(::testing::_));
  EXPECT_THAT(original->getAttribute("d"), ::testing::Optional(RcString("M 0 0 L 10 0")));
}

TEST_F(PenTransformChainTest, ChainWhoseDeterminantOverflowsIsNotEditable) {
  ASSERT_NO_FATAL_FAILURE(LoadAndSelect(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="200" height="200">
              <path id="p" transform="scale(1e200)" d="M 0 0 L 1e-198 0" fill="none"
                    stroke="black"/>
            </svg>)svg"));
  ASSERT_THAT(std::isfinite(documentFromLocal_.determinant()), ::testing::IsFalse());

  EXPECT_THAT(tool.hoverIntentAt(app, Vector2d(0, 0), MouseModifiers{}),
              ::testing::Eq(PenHoverIntent::PlaceAnchor))
      << "the inverse would map every pointer position onto the origin";
}

/// Pen tests on a selected path with several subpaths.
class PenCompoundPathTest : public PenToolTest {
protected:
  /// Load a document holding one path with data \p pathData and select it.
  void LoadAndSelect(std::string_view pathData) {
    const std::string svg =
        R"(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100"><path id="p" d=")" +
        std::string(pathData) + R"(" fill="black"/></svg>)";
    ASSERT_THAT(app.loadFromString(svg), ::testing::IsTrue());
    const std::optional<svg::SVGElement> selected = app.document().document().querySelector("#p");
    ASSERT_THAT(selected, ::testing::Optional(::testing::_));
    app.setSelection(*selected);
  }
};

TEST_F(PenCompoundPathTest, AnchorDragEditsOnlyItsSubpathAndKeepsTheOthersByteStable) {
  ASSERT_NO_FATAL_FAILURE(LoadAndSelect("M0,0 L10,0 10,10Z M 30 30 l 10 0 l 0 10 z"));
  const std::size_t history = app.undoTimeline().entryCount();

  tool.onMouseDown(app, Vector2d(40, 30), MouseModifiers{});
  ASSERT_THAT(tool.isDraggingAnchor(), ::testing::IsTrue());
  tool.onMouseMove(app, Vector2d(44, 30), /*buttonHeld=*/true);
  tool.onMouseUp(app, Vector2d(44, 30));
  ASSERT_THAT(app.flushFrame(), ::testing::IsTrue());

  EXPECT_THAT(std::string(path().d()),
              ::testing::Eq("M0,0 L10,0 10,10Z M 30 30 L 44 30 L 40 40 Z"));
  EXPECT_THAT(app.undoTimeline().entryCount(), ::testing::Eq(history + 1));
  app.undo();
  (void)app.flushFrame();
  EXPECT_THAT(std::string(path().d()), ::testing::Eq("M0,0 L10,0 10,10Z M 30 30 l 10 0 l 0 10 z"));
}

TEST_F(PenCompoundPathTest, EditingAnEarlierSubpathKeepsARelativeLaterSubpathInPlace) {
  // The second subpath starts with a relative moveto from the first subpath's end point.
  ASSERT_NO_FATAL_FAILURE(LoadAndSelect("M 0 0 L 10 0 m 20 0 l 5 0"));

  tool.onMouseDown(app, Vector2d(10, 0), MouseModifiers{});
  tool.onMouseMove(app, Vector2d(12, 0), /*buttonHeld=*/true);
  tool.onMouseUp(app, Vector2d(12, 0));
  ASSERT_THAT(app.flushFrame(), ::testing::IsTrue());

  EXPECT_THAT(std::string(path().d()), ::testing::Eq("M 0 0 L 12 0 M 30 0 L 35 0"));
}

TEST_F(PenCompoundPathTest, SegmentClickInsertsIntoTheHitSubpath) {
  ASSERT_NO_FATAL_FAILURE(LoadAndSelect("M 0 0 L 40 0 M 0 50 L 40 50"));

  const std::size_t history = app.undoTimeline().entryCount();

  tool.onMouseDown(app, Vector2d(20, 50), MouseModifiers{});
  tool.onMouseUp(app, Vector2d(20, 50));
  ASSERT_THAT(app.flushFrame(), ::testing::IsTrue());

  EXPECT_THAT(std::string(path().d()), ::testing::Eq("M 0 0 L 40 0 M 0 50 L 20 50 L 40 50"));
  EXPECT_THAT(app.undoTimeline().entryCount(), ::testing::Eq(history + 1));
}

TEST_F(PenCompoundPathTest, LivePreviewDrawsEverySubpathDuringADrag) {
  ASSERT_NO_FATAL_FAILURE(LoadAndSelect("M 0 0 L 10 0 L 10 10 Z M 30 30 L 40 30 L 40 40 Z"));

  tool.onMouseDown(app, Vector2d(40, 30), MouseModifiers{});
  tool.onMouseMove(app, Vector2d(44, 30), /*buttonHeld=*/true);
  const std::shared_ptr<const Path> preview = tool.previewPath();
  ASSERT_THAT(preview, ::testing::NotNull());
  EXPECT_THAT(preview->toSVGPathData(),
              ::testing::Eq("M 0 0 L 10 0 L 10 10 Z M 30 30 L 44 30 L 40 40 Z"));
  tool.onMouseUp(app, Vector2d(44, 30));
}

TEST_F(PenCompoundPathTest, ClickingAnOpenSubpathEndResumesThatSubpath) {
  ASSERT_NO_FATAL_FAILURE(LoadAndSelect("M 0 0 L 10 0 L 10 10 Z M 30 30 L 40 30"));

  tool.onMouseDown(app, Vector2d(40, 30), MouseModifiers{});
  tool.onMouseUp(app, Vector2d(40, 30));
  ASSERT_THAT(tool.isDrafting(), ::testing::IsTrue());
  tool.onMouseDown(app, Vector2d(40, 60), MouseModifiers{});
  tool.onMouseUp(app, Vector2d(40, 60));
  ASSERT_THAT(tool.commitOpenPath(app), ::testing::IsTrue());
  ASSERT_THAT(app.flushFrame(), ::testing::IsTrue());

  EXPECT_THAT(std::string(path().d()),
              ::testing::Eq("M 0 0 L 10 0 L 10 10 Z M 30 30 L 40 30 L 40 60"));
}

TEST_F(PenCompoundPathTest, ResumedEarlierSubpathTakesRemovalsAndClosesAsOneUndoStep) {
  ASSERT_NO_FATAL_FAILURE(LoadAndSelect("M 0 0 L 10 0 M 30 30 L 40 30"));
  const std::size_t history = app.undoTimeline().entryCount();

  tool.onMouseDown(app, Vector2d(10, 0), MouseModifiers{});
  tool.onMouseUp(app, Vector2d(10, 0));
  ASSERT_THAT(tool.isDrafting(), ::testing::IsTrue());
  tool.onMouseDown(app, Vector2d(10, 30), MouseModifiers{});
  tool.onMouseUp(app, Vector2d(10, 30));
  ASSERT_THAT(tool.removeLastAnchor(app), ::testing::IsTrue());
  tool.onMouseDown(app, Vector2d(10, 20), MouseModifiers{});
  tool.onMouseUp(app, Vector2d(10, 20));
  tool.onMouseDown(app, Vector2d(0, 0), MouseModifiers{});
  tool.onMouseUp(app, Vector2d(0, 0));
  ASSERT_THAT(app.flushFrame(), ::testing::IsTrue());

  EXPECT_THAT(tool.isDrafting(), ::testing::IsFalse()) << "clicking the first anchor closes";
  EXPECT_THAT(std::string(path().d()), ::testing::Eq("M 0 0 L 10 0 L 10 20 Z M 30 30 L 40 30"));
  EXPECT_THAT(app.undoTimeline().entryCount(), ::testing::Eq(history + 1));
  app.undo();
  (void)app.flushFrame();
  EXPECT_THAT(std::string(path().d()), ::testing::Eq("M 0 0 L 10 0 M 30 30 L 40 30"));
}

/// Abandoning a resumed draft on an existing path keeps the session's edits as one undo step.
class PenAbandonResumedDraftTest : public PenCompoundPathTest {
protected:
  /// Click the open end at \p end to resume drafting, then press Delete \p deletes times.
  void ResumeAndDelete(const Vector2d& end, int deletes) {
    tool.onMouseDown(app, end, MouseModifiers{});
    tool.onMouseUp(app, end);
    ASSERT_THAT(tool.isDrafting(), ::testing::IsTrue());
    for (int i = 0; i < deletes; ++i) {
      tool.onKeyDown(app, ToolKey::Delete);
      (void)app.flushFrame();
    }
  }

  /// Expects \p expectedData after the abandon, one new undo entry, and that one undo restores
  /// \p originalData exactly.
  void ExpectOneUndoStep(std::string_view originalData, std::string_view expectedData,
                         std::size_t history) {
    (void)app.flushFrame();
    EXPECT_THAT(tool.isDrafting(), ::testing::IsFalse());
    EXPECT_THAT(std::string(path().d()), ::testing::Eq(expectedData));
    EXPECT_THAT(app.undoTimeline().entryCount(), ::testing::Eq(history + 1));
    app.undo();
    (void)app.flushFrame();
    EXPECT_THAT(std::string(path().d()), ::testing::Eq(originalData));
  }
};

TEST_F(PenAbandonResumedDraftTest, DeletingASinglePathToOneAnchorIsOneUndoStep) {
  constexpr std::string_view kData = "M 10 10 L 50 10 L 50 50";
  ASSERT_NO_FATAL_FAILURE(LoadAndSelect(kData));
  const std::size_t history = app.undoTimeline().entryCount();

  ASSERT_NO_FATAL_FAILURE(ResumeAndDelete(Vector2d(50, 50), 3));

  ExpectOneUndoStep(kData, "M 10 10", history);
}

TEST_F(PenAbandonResumedDraftTest, EscapeOnASinglePathAtOneAnchorIsOneUndoStep) {
  constexpr std::string_view kData = "M 10 10 L 50 10 L 50 50";
  ASSERT_NO_FATAL_FAILURE(LoadAndSelect(kData));
  const std::size_t history = app.undoTimeline().entryCount();

  ASSERT_NO_FATAL_FAILURE(ResumeAndDelete(Vector2d(50, 50), 2));
  tool.onKeyDown(app, ToolKey::Escape);

  ExpectOneUndoStep(kData, "M 10 10", history);
}

TEST_F(PenAbandonResumedDraftTest, DeletingASubpathToOneAnchorDropsItAsOneUndoStep) {
  constexpr std::string_view kData = "M 0 0 L 10 0 M 30 30 L 40 30";
  ASSERT_NO_FATAL_FAILURE(LoadAndSelect(kData));
  const std::size_t history = app.undoTimeline().entryCount();

  ASSERT_NO_FATAL_FAILURE(ResumeAndDelete(Vector2d(10, 0), 2));

  ExpectOneUndoStep(kData, "M 30 30 L 40 30", history);
}

TEST_F(PenAbandonResumedDraftTest, EscapeOnASubpathAtOneAnchorDropsItAsOneUndoStep) {
  constexpr std::string_view kData = "M 0 0 L 10 0 M 30 30 L 40 30";
  ASSERT_NO_FATAL_FAILURE(LoadAndSelect(kData));
  const std::size_t history = app.undoTimeline().entryCount();

  ASSERT_NO_FATAL_FAILURE(ResumeAndDelete(Vector2d(10, 0), 1));
  tool.onKeyDown(app, ToolKey::Escape);

  ExpectOneUndoStep(kData, "M 30 30 L 40 30", history);
}

TEST_F(PenAbandonResumedDraftTest, CommittingAnUneditedResumeRecordsNothing) {
  constexpr std::string_view kData = "M10,10 L50,10";
  ASSERT_NO_FATAL_FAILURE(LoadAndSelect(kData));
  const std::size_t history = app.undoTimeline().entryCount();

  ASSERT_NO_FATAL_FAILURE(ResumeAndDelete(Vector2d(50, 10), 0));
  tool.onKeyDown(app, ToolKey::Enter);
  (void)app.flushFrame();

  EXPECT_THAT(tool.isDrafting(), ::testing::IsFalse());
  EXPECT_THAT(std::string(path().d()), ::testing::Eq(kData)) << "an unedited resume keeps the text";
  EXPECT_THAT(app.undoTimeline().entryCount(), ::testing::Eq(history));
}

TEST_F(PenAbandonResumedDraftTest, FinishingAResumedLoneMoveToKeepsIt) {
  constexpr std::string_view kData = "M 0 0 L 10 0 M 50 50";
  ASSERT_NO_FATAL_FAILURE(LoadAndSelect(kData));
  const std::size_t history = app.undoTimeline().entryCount();

  ASSERT_NO_FATAL_FAILURE(ResumeAndDelete(Vector2d(50, 50), 0));
  tool.onKeyDown(app, ToolKey::Escape);
  (void)app.flushFrame();

  EXPECT_THAT(tool.isDrafting(), ::testing::IsFalse());
  EXPECT_THAT(std::string(path().d()), ::testing::Eq(kData));
  EXPECT_THAT(app.undoTimeline().entryCount(), ::testing::Eq(history));
}

TEST_F(PenAbandonResumedDraftTest, FinishingMidDragOfALoneMoveToKeepsTheMovedPoint) {
  ASSERT_NO_FATAL_FAILURE(LoadAndSelect("M 0 0 L 10 0 M 50 50"));
  const std::size_t history = app.undoTimeline().entryCount();

  tool.onMouseDown(app, Vector2d(50, 50), MouseModifiers{});
  tool.onMouseMove(app, Vector2d(60, 55), /*buttonHeld=*/true);
  tool.onKeyDown(app, ToolKey::Escape);
  (void)app.flushFrame();

  EXPECT_THAT(tool.isDrafting(), ::testing::IsFalse());
  EXPECT_THAT(std::string(path().d()), ::testing::Eq("M 0 0 L 10 0 M 60 55"));
  EXPECT_THAT(app.undoTimeline().entryCount(), ::testing::Eq(history + 1));
}

TEST_F(PenAbandonResumedDraftTest, FinishingAPressOnALoneMoveToChangesNothing) {
  constexpr std::string_view kData = "M 0 0 L 10 0 M 50 50";
  ASSERT_NO_FATAL_FAILURE(LoadAndSelect(kData));
  const std::size_t history = app.undoTimeline().entryCount();

  tool.onMouseDown(app, Vector2d(50, 50), MouseModifiers{});
  tool.onKeyDown(app, ToolKey::Escape);
  (void)app.flushFrame();

  EXPECT_THAT(tool.isDrafting(), ::testing::IsFalse());
  EXPECT_THAT(std::string(path().d()), ::testing::Eq(kData));
  EXPECT_THAT(app.undoTimeline().entryCount(), ::testing::Eq(history));
}

TEST_F(PenToolTest, UneditedResumeLeavesAnotherQueuedUndoInPlace) {
  constexpr std::string_view kSvg =
      R"(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
           <path id="p" d="M 0 0 L 10 0" fill="none" stroke="black"/>
           <rect id="r" width="5" height="5"/>
         </svg>)";
  ASSERT_TRUE(app.loadFromString(kSvg));
  const std::optional<svg::SVGElement> selected = app.document().document().querySelector("#p");
  const std::optional<svg::SVGElement> rect = app.document().document().querySelector("#r");
  ASSERT_THAT(selected, ::testing::Optional(::testing::_));
  ASSERT_THAT(rect, ::testing::Optional(::testing::_));
  app.setSelection(*selected);

  tool.onMouseDown(app, Vector2d(10, 0), MouseModifiers{});
  tool.onMouseUp(app, Vector2d(10, 0));
  ASSERT_THAT(tool.isDrafting(), ::testing::IsTrue());

  // Another edit queues its own undo for the same flush while the pen draft is open.
  const std::string before(app.document().document().source());
  app.applyMutation(EditorCommand::SetAttributeCommand(*rect, "width", "7"));
  app.recordDocumentSourceUndoOnNextFlush("Resize rect", *rect, before);
  tool.onKeyDown(app, ToolKey::Enter);
  (void)app.flushFrame();

  EXPECT_THAT(app.undoTimeline().nextUndoLabel(),
              ::testing::Optional(std::string_view("Resize rect")))
      << "a pen session that wrote nothing must not replace another queued undo";
}

}  // namespace
}  // namespace donner::editor
