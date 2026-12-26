#include "donner/editor/FramePresentation.h"

#include "donner/editor/EditorApp.h"
#include "donner/editor/PresentedFrameComposer.h"
#include "donner/editor/tests/FramePresentationTestAccess.h"
#include "donner/svg/internal/TransientTransform.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"

namespace donner::editor {
namespace {

using testing::ElementsAre;
using testing::Eq;
using testing::IsEmpty;
using testing::IsFalse;
using testing::IsTrue;
using testing::Ne;
using testing::SizeIs;

constexpr std::string_view kRect =
    R"(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
  <rect id="rect" x="10" y="10" width="20" height="20" fill="red"/></svg>)";

PresentationIdentity Identity(EditorApp& app, std::uint64_t captureId) {
  return PresentationIdentity{.captureId = captureId,
                              .documentGeneration = app.document().documentGeneration(),
                              .documentRevision = app.document().document().handle()->revision(),
                              .version = app.document().currentFrameVersion(),
                              .geometryRevision = app.document().nonTransformRevision(),
                              .fontResourceRevision = app.document().fontResourceRevision()};
}

std::shared_ptr<const CapturedPresentation> Capture(EditorApp& app, std::uint64_t id) {
  std::vector<Entity> independent;
  for (const auto& element : app.selectedElements()) {
    independent.push_back(element.entity());
  }
  return CapturedPresentation::Capture(app.document().document(), Identity(app, id),
                                       app.selectedElements(), {}, independent);
}

GlTextureCache::TileView RectTile(Entity entity, double rasterX, double composeX) {
  GlTextureCache::TileView tile;
  tile.texture = 1;
  tile.id = "rect";
  tile.kind = RenderResult::CompositedTile::Kind::Layer;
  tile.layerEntity = entity;
  tile.canvasOffsetDoc = Vector2d(rasterX, 10.0);
  tile.bitmapDimsDoc = Vector2d(20.0, 20.0);
  tile.bitmapDimsPx = Vector2i(20, 20);
  tile.documentFromCachedDocument = Transform2d::Translate(composeX, 0.0);
  tile.dragTranslationDoc = Vector2d(composeX, 0.0);
  return tile;
}

FramePresentationInput Input(EditorApp& app, SelectTool& tool, std::uint64_t frameId) {
  FramePresentationInput input;
  input.frameId = frameId;
  input.viewport.documentViewBox = Box2d::FromXYWH(0.0, 0.0, 100.0, 100.0);
  input.viewport.paneSize = Vector2d(512.0, 512.0);
  input.viewport.zoom = 1.93;
  input.paneClipRect = Box2d(Vector2d::Zero(), input.viewport.paneSize);
  input.documentIdentity = Identity(app, 0);
  input.desired = tool.activeDragPreview();
  for (const auto& element : app.selectedElements()) {
    input.selection.push_back(element.entity());
  }
  return input;
}

void ExpectRectAt(const FramePresentation& frame, double x) {
  ASSERT_THAT(frame.tiles(), SizeIs(1));
  ASSERT_THAT(frame.chrome().paths, SizeIs(1));
  EXPECT_THAT(frame.chrome().paths.front().pathDoc.bounds(),
              Eq(Box2d::FromXYWH(x, 10.0, 20.0, 20.0)));
  const auto& tile = frame.tiles().front();
  const auto quad = ComputePresentedTileQuad(
      PresentedFrameTileGeometry{.canvasOffsetDoc = tile.canvasOffsetDoc,
                                 .bitmapDimsDoc = tile.bitmapDimsDoc,
                                 .documentFromCachedDocument = tile.documentFromCachedDocument},
      frame.framebufferFromDocument(Vector2d(1.0, 1.0)), std::nullopt);
  ASSERT_THAT(quad, Ne(std::nullopt));
  EXPECT_NEAR(quad->topLeft.x, x * 1.93, 1e-8);
  EXPECT_NEAR(quad->topRight.x, (x + 20.0) * 1.93, 1e-8);
  EXPECT_NEAR(quad->topLeft.y, 10.0 * 1.93, 1e-8);
}

TEST(FramePresentationTest, SealsInputIdentityWithThePresentedPixels) {
  EditorApp app;
  ASSERT_THAT(app.loadFromString(kRect), IsTrue());
  app.setSelection(*app.document().document().querySelector("#rect"));
  SelectTool tool;
  const auto capture = Capture(app, 1);
  ASSERT_THAT(capture, Ne(nullptr));
  const auto resources = FramePresentationTestAccess::resources(
      capture, {RectTile(capture->selection().front(), 10.0, 0.0)});
  auto input = Input(app, tool, 1);
  input.inputIdentity = {
      .pointerPosition = Vector2d(12.0, 34.0),
      .mouseDown = true,
  };

  const auto frame = FramePresentation::Build(resources, input).frame;
  ASSERT_THAT(frame, Ne(nullptr));
  input.inputIdentity = {
      .pointerPosition = Vector2d(91.0, 92.0),
      .mouseDown = false,
  };

  EXPECT_DOUBLE_EQ(frame->inputIdentity().pointerPosition.x, 12.0);
  EXPECT_DOUBLE_EQ(frame->inputIdentity().pointerPosition.y, 34.0);
  EXPECT_THAT(frame->inputIdentity().mouseDown, IsTrue());

  input.representedResourceInputIdentity = PresentationInputIdentity{
      .pointerPosition = Vector2d(56.0, 78.0),
      .mouseDown = true,
  };
  const auto retained = FramePresentation::Build(resources, input).frame;
  ASSERT_THAT(retained, Ne(nullptr));
  EXPECT_DOUBLE_EQ(retained->inputIdentity().pointerPosition.x, 56.0);
  EXPECT_DOUBLE_EQ(retained->inputIdentity().pointerPosition.y, 78.0);
  EXPECT_THAT(retained->inputIdentity().mouseDown, IsTrue());
}

TEST(FramePresentationTest, SecondDragAndLateRasterShareOnePose) {
  EditorApp app;
  ASSERT_THAT(app.loadFromString(kRect), IsTrue());
  SelectTool tool;
  tool.onMouseDown(app, Vector2d(15.0, 15.0), MouseModifiers{});
  tool.onMouseMove(app, Vector2d(35.0, 15.0), true);
  ASSERT_THAT(app.flushFrame(), IsTrue());
  const auto first = Capture(app, 1);
  ASSERT_THAT(first, Ne(nullptr));
  const Entity entity = first->selection().front();
  const auto stale = FramePresentationTestAccess::resources(first, {RectTile(entity, 10.0, 20.0)});
  tool.onMouseMove(app, Vector2d(65.0, 15.0), true);
  ASSERT_THAT(app.flushFrame(), IsTrue());
  tool.onMouseUp(app, Vector2d(65.0, 15.0));
  tool.onMouseDown(app, Vector2d(65.0, 15.0), MouseModifiers{});
  tool.onMouseMove(app, Vector2d(70.0, 15.0), true);
  auto frame = FramePresentation::Build(stale, Input(app, tool, 1)).frame;
  ASSERT_THAT(frame, Ne(nullptr));
  EXPECT_THAT(frame->followsPointer(), IsTrue());
  ExpectRectAt(*frame, 65.0);

  ASSERT_THAT(app.flushFrame(), IsTrue());
  const auto second = Capture(app, 2);
  const auto rerasterized =
      FramePresentationTestAccess::resources(second, {RectTile(entity, 65.0, 0.0)});
  tool.onMouseMove(app, Vector2d(75.0, 15.0), true);
  const auto beforeArrival = FramePresentation::Build(stale, Input(app, tool, 2)).frame;
  const auto afterArrival = FramePresentation::Build(rerasterized, Input(app, tool, 3)).frame;
  ASSERT_THAT(beforeArrival, Ne(nullptr));
  ASSERT_THAT(afterArrival, Ne(nullptr));
  ExpectRectAt(*beforeArrival, 70.0);
  ExpectRectAt(*afterArrival, 70.0);
  EXPECT_THAT(afterArrival->identity().captureId, Eq(2u));
}

TEST(FramePresentationTest, FlattenedSelectionKeepsPixelsAndChromeAtCapturedPose) {
  EditorApp app;
  ASSERT_THAT(app.loadFromString(kRect), IsTrue());
  SelectTool tool;
  tool.onMouseDown(app, Vector2d(15.0, 15.0), MouseModifiers{});
  const auto captured = Capture(app, 1);
  auto flattened = RectTile(captured->selection().front(), 10.0, 0.0);
  flattened.layerEntity = entt::null;
  flattened.kind = RenderResult::CompositedTile::Kind::Segment;
  const auto resources = FramePresentationTestAccess::resources(captured, {flattened});
  tool.onMouseMove(app, Vector2d(45.0, 15.0), true);
  const auto frame = FramePresentation::Build(resources, Input(app, tool, 1)).frame;
  ASSERT_THAT(frame, Ne(nullptr));
  EXPECT_THAT(frame->followsPointer(), IsFalse());
  ExpectRectAt(*frame, 10.0);
}

TEST(FramePresentationTest, DifferentCapturedSelectionCannotAnnotateTheRaster) {
  EditorApp app;
  ASSERT_THAT(app.loadFromString(kRect), IsTrue());
  SelectTool tool;
  tool.onMouseDown(app, Vector2d(15.0, 15.0), MouseModifiers{});
  const auto captured = Capture(app, 1);
  const auto resources = FramePresentationTestAccess::resources(
      captured, {RectTile(captured->selection().front(), 10.0, 0.0)});
  auto input = Input(app, tool, 1);
  input.selection.clear();
  const auto frame = FramePresentation::Build(resources, input).frame;
  ASSERT_THAT(frame, Ne(nullptr));
  EXPECT_THAT(frame->hasSelectionGeometry(), IsFalse());
  EXPECT_THAT(frame->chrome().paths, IsEmpty());
  EXPECT_THAT(frame->chrome().handleAnchorsDoc, IsEmpty());
  EXPECT_THAT(frame->tiles(), SizeIs(1));
}

TEST(FramePresentationTest, PartialRasterCannotMoveAnUncapturedRegionIntoView) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kRect));
  SelectTool tool;
  tool.onMouseDown(app, Vector2d(15.0, 15.0), MouseModifiers{});
  const auto capture = Capture(app, 1);
  auto partial = RectTile(capture->selection().front(), 10.0, 0.0);
  partial.bitmapDimsDoc.x = 10.0;
  partial.bitmapDimsPx.x = 10;
  const auto resources = FramePresentationTestAccess::resources(capture, {partial});
  tool.onMouseMove(app, Vector2d(25.0, 15.0), true);
  const auto frame = FramePresentation::Build(resources, Input(app, tool, 1)).frame;
  ASSERT_NE(frame, nullptr);
  EXPECT_FALSE(frame->followsPointer());
  EXPECT_EQ(frame->chrome().paths.front().pathDoc.bounds(),
            Box2d::FromXYWH(10.0, 10.0, 20.0, 20.0));
  EXPECT_TRUE(
      SamePresentationTransform(frame->tiles().front().documentFromCachedDocument, Transform2d()));
}

TEST(FramePresentationTest,
     RetainedDisplayedPoseSurvivesDeselectionAndRejectsIncompleteReplacement) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kRect));
  SelectTool tool;
  tool.onMouseDown(app, Vector2d(15.0, 15.0), MouseModifiers{});
  const auto capture = Capture(app, 1);
  const Entity entity = capture->selection().front();
  const auto resources = FramePresentationTestAccess::resources(capture, {RectTile(entity, 10, 0)});
  tool.onMouseMove(app, Vector2d(35.0, 15.0), true);
  const auto moved = FramePresentation::Build(resources, Input(app, tool, 1)).frame;
  ASSERT_NE(moved, nullptr);
  ExpectRectAt(*moved, 30);
  auto deselected = Input(app, tool, 2);
  deselected.selection.clear();
  deselected.desired.reset();
  // The movement is still queued for the document, so the raster is not the final scene.
  deselected.pendingDocumentMutations = app.document().hasPendingMutations();
  ASSERT_THAT(deselected.pendingDocumentMutations, IsTrue());
  const auto retained = FramePresentation::Build(resources, deselected, nullptr, moved).frame;
  ASSERT_NE(retained, nullptr);
  EXPECT_TRUE(retained->chrome().paths.empty());
  EXPECT_EQ(retained->tiles().front().documentFromCachedDocument.translation(), Vector2d(20, 0));
  EXPECT_THAT(retained->overrides(), SizeIs(1));
  auto incomplete = RectTile(entity, 10, 0);
  incomplete.bitmapDimsDoc.x = 5;
  const auto cropped = FramePresentationTestAccess::resources(capture, {incomplete});
  deselected.frameId++;
  EXPECT_EQ(FramePresentation::Build(cropped, deselected, nullptr, retained).frame, nullptr);
}

TEST(FramePresentationTest, FractionalRasterKeepsMovableTilesInsteadOfFlattenedOverview) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 892 512">
      <rect id="target" x="300" y="350" width="20" height="20" fill="red"/>
    </svg>
  )svg"));
  SelectTool tool;
  tool.onMouseDown(app, Vector2d(305, 355), MouseModifiers{});
  const auto capture = Capture(app, 1);
  ASSERT_EQ(capture->selection().size(), 1u);
  auto tile = RectTile(capture->selection().front(), 300, 0);
  tile.canvasOffsetDoc.y = 350;
  auto flattened = tile;
  flattened.layerEntity = entt::null;
  flattened.kind = RenderResult::CompositedTile::Kind::Segment;
  auto input = Input(app, tool, 1);
  input.viewport.documentViewBox = Box2d::FromXYWH(0, 0, 892, 512);
  input.viewport.paneOrigin = Vector2d(40, 8);
  input.viewport.paneSize = Vector2d(1025, 884);
  input.viewport.devicePixelRatio = 2;
  input.viewport.zoom = 1.93;
  input.viewport.panDocPoint = Vector2d(302, 390);
  input.viewport.panScreenPoint = Vector2d(550, 440);
  input.paneClipRect =
      Box2d(input.viewport.paneOrigin, input.viewport.paneOrigin + input.viewport.paneSize);
  const auto raster = input.viewport.rasterViewport();
  ASSERT_TRUE(raster.viewportBounded);
  const auto resources = FramePresentationTestAccess::resources(
      capture, {tile},
      {.activeTilesViewportBounded = true, .activeRasterDocumentRect = raster.documentRect},
      capture, {flattened});
  tool.onMouseMove(app, Vector2d(310, 355), true);
  input.desired = tool.activeDragPreview();
  const auto frame = FramePresentation::Build(resources, input).frame;
  ASSERT_NE(frame, nullptr);
  EXPECT_TRUE(frame->followsPointer())
      << "Subpixel artboard rounding must not replace the complete movable tile with an overview.";
  ASSERT_THAT(frame->tiles(), SizeIs(1));
  EXPECT_EQ(frame->tiles().front().layerEntity, capture->selection().front());
}

TEST(FramePresentationTest, ZoomOutRequiresCompatibleCompleteOverview) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kRect));
  SelectTool tool;
  tool.onMouseDown(app, Vector2d(15.0, 15.0), MouseModifiers{});
  const auto capture = Capture(app, 1);
  const auto tile = RectTile(capture->selection().front(), 10, 0);
  const PresentationCoverageDiagnostics coverage{
      .activeTilesViewportBounded = true,
      .activeRasterDocumentRect = Box2d::FromXYWH(0, 0, 50, 50)};
  const auto cropped = FramePresentationTestAccess::resources(capture, {tile}, coverage);
  const auto input = Input(app, tool, 1);
  EXPECT_EQ(FramePresentation::Build(cropped, input).frame, nullptr);
  const auto paired =
      FramePresentationTestAccess::resources(capture, {tile}, coverage, capture, {tile});
  const auto frame = FramePresentation::Build(paired, input).frame;
  ASSERT_NE(frame, nullptr);
  ExpectRectAt(*frame, 10);
  app.document().document().querySelector("#rect")->setAttribute("x", "60");
  const auto changed = Capture(app, 2);
  ASSERT_EQ(changed->identity().version, capture->identity().version);
  ASSERT_NE(changed->identity().documentRevision, capture->identity().documentRevision);
  const auto torn =
      FramePresentationTestAccess::resources(changed, {tile}, coverage, capture, {tile});
  EXPECT_EQ(FramePresentation::Build(torn, input).frame, nullptr);
}

/// Sharp tiles for the left upper quarter of a selected document, and an overview of all of it.
class OverviewInfillTest : public testing::Test {
protected:
  void SetUp() override {
    ASSERT_THAT(app_.loadFromString(kRect), IsTrue());
    tool_.onMouseDown(app_, Vector2d(15.0, 15.0), MouseModifiers{});
    capture_ = Capture(app_, 1);
    entity_ = capture_->selection().front();
    resources_ = Resources(capture_, capture_, 50.0);
  }

  /// Active tiles for the left upper \p activeSize of the document, and an overview of all of it.
  /// The layer tiles hold the pose of their capture, \p activeMove and \p overviewMove to the
  /// right.
  std::shared_ptr<const GlTextureCache::PresentationResources> Resources(
      const std::shared_ptr<const CapturedPresentation>& active,
      const std::shared_ptr<const CapturedPresentation>& overview, double activeSize,
      double activeMove = 0.0, double overviewMove = 0.0) const {
    return FramePresentationTestAccess::resources(
        active,
        {Background("active", activeSize, static_cast<int>(activeSize)),
         Layer("active layer", activeMove)},
        {.activeTilesViewportBounded = true,
         .overviewInfillAvailable = true,
         .activeRasterDocumentRect = Box2d::FromXYWH(0, 0, activeSize, activeSize),
         .overviewRasterDocumentRect = Box2d::FromXYWH(0, 0, 100, 100)},
        overview, {Background("overview", 100.0, 25), Layer("overview layer", overviewMove)});
  }

  /// Where the frame draws the rectangle, once for each part of the pane that draws it.
  static std::vector<double> RectPositions(const FramePresentation& frame) {
    std::vector<double> positions;
    for (const auto* tiles : {&frame.tiles(), &frame.overviewTiles()}) {
      for (const auto& tile : *tiles) {
        if (tile.kind == RenderResult::CompositedTile::Kind::Layer) {
          positions.push_back(
              tile.documentFromCachedDocument.transformPosition(tile.canvasOffsetDoc).x);
        }
      }
    }
    return positions;
  }

  static GlTextureCache::TileView Background(std::string id, double sizeDoc, int sizePx) {
    GlTextureCache::TileView tile;
    tile.texture = 1;
    tile.id = std::move(id);
    tile.bitmapDimsDoc = Vector2d(sizeDoc, sizeDoc);
    tile.bitmapDimsPx = Vector2i(sizePx, sizePx);
    return tile;
  }

  GlTextureCache::TileView Layer(std::string id, double move) const {
    GlTextureCache::TileView tile = RectTile(entity_, 10, move);
    tile.id = std::move(id);
    return tile;
  }

  /// A pane of 50 by 50 pixels at 100%, with \p center of the document in its middle.
  FramePresentationInput InputAt(const Vector2d& center) {
    auto input = Input(app_, tool_, nextFrameId_++);
    input.desired.reset();
    input.viewport.zoom = 1.0;
    input.viewport.paneSize = Vector2d(50, 50);
    input.viewport.panDocPoint = center;
    input.viewport.panScreenPoint = Vector2d(25, 25);
    input.paneClipRect = Box2d::FromXYWH(0, 0, 50, 50);
    return input;
  }

  static std::vector<std::string> Ids(const std::vector<GlTextureCache::TileView>& tiles) {
    std::vector<std::string> ids;
    for (const auto& tile : tiles) {
      ids.push_back(tile.id);
    }
    return ids;
  }

  EditorApp app_;
  SelectTool tool_;
  std::shared_ptr<const CapturedPresentation> capture_;
  std::shared_ptr<const GlTextureCache::PresentationResources> resources_;
  Entity entity_ = entt::null;
  std::uint64_t nextFrameId_ = 1;
};

TEST_F(OverviewInfillTest, FillsOnlyWhatTheActiveTilesLeaveUncovered) {
  const auto covered = FramePresentation::Build(resources_, InputAt(Vector2d(25, 25))).frame;
  ASSERT_THAT(covered, testing::NotNull());
  EXPECT_THAT(Ids(covered->tiles()), ElementsAre("active", "active layer"));
  EXPECT_THAT(Ids(covered->overviewTiles()), IsEmpty());

  // The document moves five pixels to the left, and the active tiles leave a strip on the right.
  const auto input = InputAt(Vector2d(30, 25));
  const auto panned = FramePresentation::Build(resources_, input, nullptr, covered).frame;
  ASSERT_THAT(panned, testing::NotNull());
  EXPECT_THAT(Ids(panned->tiles()), ElementsAre("active", "active layer"));
  EXPECT_THAT(Ids(panned->overviewTiles()), ElementsAre("overview", "overview layer"));
  EXPECT_THAT(panned->usesOverviewRaster(), IsFalse());
  EXPECT_THAT(panned->rasterDocumentRect(), Eq(Box2d::FromXYWH(0, 0, 50, 50)));
  EXPECT_THAT(FramePresentation::CaptureForFrame(resources_, input), Eq(resources_->capture()));
}

TEST_F(OverviewInfillTest, OverviewAloneIsShownWhereNoActiveTileReaches) {
  const auto frame = FramePresentation::Build(resources_, InputAt(Vector2d(75, 75))).frame;
  ASSERT_THAT(frame, testing::NotNull());
  EXPECT_THAT(Ids(frame->tiles()), ElementsAre("overview", "overview layer"));
  EXPECT_THAT(Ids(frame->overviewTiles()), IsEmpty());
  EXPECT_THAT(frame->usesOverviewRaster(), IsTrue());
}

TEST_F(OverviewInfillTest, MovedObjectsAreShownFromTheOverviewAlone) {
  // The active layer has no pixels from outside its raster, so moving it would open a gap.
  auto dragged = InputAt(Vector2d(30, 25));
  tool_.onMouseMove(app_, Vector2d(35, 15), true);
  dragged.desired = tool_.activeDragPreview();
  const auto frame = FramePresentation::Build(resources_, dragged).frame;
  ASSERT_THAT(frame, testing::NotNull());
  EXPECT_THAT(frame->followsPointer(), IsTrue());
  EXPECT_THAT(Ids(frame->tiles()), ElementsAre("overview", "overview layer"));
  EXPECT_THAT(Ids(frame->overviewTiles()), IsEmpty());

  // The pose stays displayed until a raster holds it, also without a pointer that moves it.
  auto held = InputAt(Vector2d(30, 25));
  held.pendingDocumentMutations = true;
  EXPECT_THAT(FramePresentation::CaptureForFrame(resources_, held, frame.get()),
              Eq(resources_->overviewCapture()));
  const auto retained = FramePresentation::Build(resources_, held, nullptr, frame).frame;
  ASSERT_THAT(retained, testing::NotNull());
  EXPECT_THAT(retained->overrides(), SizeIs(1));
  EXPECT_THAT(Ids(retained->tiles()), ElementsAre("overview", "overview layer"));
  EXPECT_THAT(Ids(retained->overviewTiles()), IsEmpty());
}

TEST_F(OverviewInfillTest, EveryFrameOfADragShowsTheWholePaneAtOnePose) {
  const Vector2d center(30, 25);
  std::shared_ptr<const FramePresentation> shown;
  const auto show = [&](const auto& resources, const FramePresentationInput& input) {
    const auto outcome = FramePresentation::Build(resources, input, nullptr, shown);
    if (outcome.frame != nullptr) {
      shown = outcome.frame;  // The editor keeps the last frame when it gets no new one.
    }
    return outcome.failure;
  };
  const auto dragTo = [&](double x) {
    tool_.onMouseMove(app_, Vector2d(x, 15), true);
    auto input = InputAt(center);
    input.desired = tool_.activeDragPreview();
    return input;
  };

  // At rest, both parts draw the rectangle where it was captured.
  ASSERT_THAT(show(resources_, InputAt(center)), Eq(FramePresentationFailure::None));
  EXPECT_THAT(Ids(shown->tiles()), ElementsAre("active", "active layer"));
  EXPECT_THAT(RectPositions(*shown), ElementsAre(10.0, 10.0));

  // The drag starts and goes on: the overview alone, at the pose of the pointer.
  ASSERT_THAT(show(resources_, dragTo(25)), Eq(FramePresentationFailure::None));
  EXPECT_THAT(Ids(shown->tiles()), ElementsAre("overview", "overview layer"));
  EXPECT_THAT(RectPositions(*shown), ElementsAre(20.0));
  ASSERT_THAT(show(resources_, dragTo(30)), Eq(FramePresentationFailure::None));
  EXPECT_THAT(Ids(shown->tiles()), ElementsAre("overview", "overview layer"));
  EXPECT_THAT(RectPositions(*shown), ElementsAre(25.0));

  // The missing part arrives during the drag: the active tiles alone, at the next pose.
  const auto complete = Resources(capture_, capture_, 100.0);
  ASSERT_THAT(show(complete, dragTo(35)), Eq(FramePresentationFailure::None));
  EXPECT_THAT(Ids(shown->tiles()), ElementsAre("active", "active layer"));
  EXPECT_THAT(Ids(shown->overviewTiles()), IsEmpty());
  EXPECT_THAT(RectPositions(*shown), ElementsAre(30.0));

  // The pointer is released and the document takes the pose, but the raster is still the old one.
  tool_.onMouseUp(app_, Vector2d(35, 15));
  ASSERT_THAT(app_.flushFrame(), IsTrue());
  ASSERT_THAT(show(resources_, InputAt(center)), Eq(FramePresentationFailure::None));
  EXPECT_THAT(Ids(shown->tiles()), ElementsAre("overview", "overview layer"));
  EXPECT_THAT(RectPositions(*shown), ElementsAre(30.0));

  // New active tiles beside the overview of the old pose are refused, and the last frame stays.
  const auto released = Capture(app_, 2);
  const auto before = shown;
  EXPECT_THAT(show(Resources(released, capture_, 50.0, 20.0), InputAt(center)),
              Eq(FramePresentationFailure::MissingOverview));
  EXPECT_THAT(shown, Eq(before));

  // With the overview of the new pose, both parts draw the rectangle there.
  ASSERT_THAT(show(Resources(released, released, 50.0, 20.0, 20.0), InputAt(center)),
              Eq(FramePresentationFailure::None));
  EXPECT_THAT(Ids(shown->tiles()), ElementsAre("active", "active layer"));
  EXPECT_THAT(Ids(shown->overviewTiles()), ElementsAre("overview", "overview layer"));
  EXPECT_THAT(RectPositions(*shown), ElementsAre(30.0, 30.0));

  // The last part arrives, and the overview goes.
  ASSERT_THAT(show(Resources(released, released, 100.0, 20.0, 20.0), InputAt(center)),
              Eq(FramePresentationFailure::None));
  EXPECT_THAT(Ids(shown->tiles()), ElementsAre("active", "active layer"));
  EXPECT_THAT(Ids(shown->overviewTiles()), IsEmpty());
  EXPECT_THAT(RectPositions(*shown), ElementsAre(30.0));
}

TEST_F(OverviewInfillTest, RasterOfTheReleasedPoseIsSplitWhileAnotherEditWaits) {
  // A drag is released, and the frame holds its pose over the raster from before.
  auto dragged = InputAt(Vector2d(30, 25));
  tool_.onMouseMove(app_, Vector2d(35, 15), true);
  dragged.desired = tool_.activeDragPreview();
  const auto moved = FramePresentation::Build(resources_, dragged).frame;
  ASSERT_THAT(moved, testing::NotNull());
  tool_.onMouseUp(app_, Vector2d(35, 15));
  ASSERT_THAT(app_.flushFrame(), IsTrue());
  const auto held =
      FramePresentation::Build(resources_, InputAt(Vector2d(30, 25)), nullptr, moved).frame;
  ASSERT_THAT(held, testing::NotNull());
  ASSERT_THAT(held->overrides(), SizeIs(1));

  // The raster of that pose arrives after the next edit of the same object was made.
  const auto released = Capture(app_, 2);
  const auto rasters = Resources(released, released, 50.0, 20.0, 20.0);
  const auto rect = app_.document().document().querySelector("#rect");
  ASSERT_THAT(rect, testing::Optional(testing::_));
  app_.document().applyMutation(
      EditorCommand::SetTransformCommand(*rect, Transform2d::Translate(40, 0)));
  const auto expectSplitAtReleasedPose = [&](const FramePresentationInput& input) {
    const auto frame = FramePresentation::Build(rasters, input, nullptr, held).frame;
    ASSERT_THAT(frame, testing::NotNull());
    EXPECT_THAT(Ids(frame->tiles()), ElementsAre("active", "active layer"));
    EXPECT_THAT(Ids(frame->overviewTiles()), ElementsAre("overview", "overview layer"));
    EXPECT_THAT(RectPositions(*frame), ElementsAre(30.0, 30.0));
  };
  auto queued = InputAt(Vector2d(30, 25));
  queued.pendingDocumentMutations = app_.document().hasPendingMutations();
  ASSERT_THAT(queued.pendingDocumentMutations, IsTrue());
  {
    SCOPED_TRACE("the edit is queued");
    expectSplitAtReleasedPose(queued);
  }

  ASSERT_THAT(app_.flushFrame(), IsTrue());
  const auto applied = InputAt(Vector2d(30, 25));
  ASSERT_THAT(applied.documentIdentity.documentRevision, Ne(released->identity().documentRevision));
  {
    SCOPED_TRACE("the edit is applied");
    expectSplitAtReleasedPose(applied);
  }
}

TEST_F(OverviewInfillTest, OnlyAMovementHidesTheActiveTiles) {
  std::shared_ptr<const FramePresentation> shown;
  const auto show = [&] {
    auto input = InputAt(Vector2d(30, 25));
    input.desired = tool_.activeDragPreview();
    ASSERT_THAT(input.desired.has_value(), IsTrue());
    shown = FramePresentation::Build(resources_, input, nullptr, shown).frame;
    ASSERT_THAT(shown, testing::NotNull());
  };

  // The button is pressed, and nothing has moved yet.
  ASSERT_NO_FATAL_FAILURE(show());
  EXPECT_THAT(Ids(shown->tiles()), ElementsAre("active", "active layer"));
  EXPECT_THAT(Ids(shown->overviewTiles()), ElementsAre("overview", "overview layer"));
  EXPECT_THAT(RectPositions(*shown), ElementsAre(10.0, 10.0));

  // The first movement.
  tool_.onMouseMove(app_, Vector2d(35, 15), true);
  ASSERT_NO_FATAL_FAILURE(show());
  EXPECT_THAT(Ids(shown->tiles()), ElementsAre("overview", "overview layer"));
  EXPECT_THAT(Ids(shown->overviewTiles()), IsEmpty());
  EXPECT_THAT(RectPositions(*shown), ElementsAre(30.0));

  // Back to the exact start. The first frame still replaces the pose of the one before.
  tool_.onMouseMove(app_, Vector2d(15, 15), true);
  ASSERT_NO_FATAL_FAILURE(show());
  EXPECT_THAT(Ids(shown->tiles()), ElementsAre("overview", "overview layer"));
  EXPECT_THAT(RectPositions(*shown), ElementsAre(10.0));
  ASSERT_NO_FATAL_FAILURE(show());
  EXPECT_THAT(Ids(shown->tiles()), ElementsAre("active", "active layer"));
  EXPECT_THAT(Ids(shown->overviewTiles()), ElementsAre("overview", "overview layer"));
  EXPECT_THAT(RectPositions(*shown), ElementsAre(10.0, 10.0));
}

TEST_F(OverviewInfillTest, RasterOfTheFinalPoseIsSplitWhileTheReleaseSettles) {
  auto dragged = InputAt(Vector2d(30, 25));
  tool_.onMouseMove(app_, Vector2d(35, 15), true);
  dragged.desired = tool_.activeDragPreview();
  const auto moved = FramePresentation::Build(resources_, dragged).frame;
  ASSERT_THAT(moved, testing::NotNull());
  tool_.onMouseUp(app_, Vector2d(35, 15));
  ASSERT_THAT(app_.flushFrame(), IsTrue());

  // The released pose is still requested when the raster of it arrives.
  const auto released = Capture(app_, 2);
  auto settling = InputAt(Vector2d(30, 25));
  settling.desired = dragged.desired;
  const auto frame = FramePresentation::Build(Resources(released, released, 50.0, 20.0, 20.0),
                                              settling, nullptr, moved)
                         .frame;
  ASSERT_THAT(frame, testing::NotNull());
  EXPECT_THAT(Ids(frame->tiles()), ElementsAre("active", "active layer"));
  EXPECT_THAT(Ids(frame->overviewTiles()), ElementsAre("overview", "overview layer"));
  EXPECT_THAT(RectPositions(*frame), ElementsAre(30.0, 30.0));
}

TEST_F(OverviewInfillTest, PressOnUnselectedObjectKeepsTheActiveTiles) {
  const auto unselected =
      CapturedPresentation::Capture(app_.document().document(), Identity(app_, 2), {});
  ASSERT_THAT(unselected->pose(entity_), Eq(std::nullopt));
  const auto rasters = Resources(unselected, unselected, 50.0);

  // Without movement, the raster of the same revision matches the gesture-start pose.
  auto pressed = InputAt(Vector2d(30, 25));
  pressed.desired = tool_.activeDragPreview();
  ASSERT_THAT(pressed.desired.has_value(), IsTrue());
  const auto frame = FramePresentation::Build(rasters, pressed).frame;
  ASSERT_THAT(frame, testing::NotNull());
  EXPECT_THAT(Ids(frame->tiles()), ElementsAre("active", "active layer"));
  EXPECT_THAT(Ids(frame->overviewTiles()), ElementsAre("overview", "overview layer"));

  // Once the pointer moves, the object counts as moved and switches to the overview alone.
  tool_.onMouseMove(app_, Vector2d(35, 15), true);
  auto movedInput = InputAt(Vector2d(30, 25));
  movedInput.desired = tool_.activeDragPreview();
  const auto moved = FramePresentation::Build(rasters, movedInput).frame;
  ASSERT_THAT(moved, testing::NotNull());
  EXPECT_THAT(Ids(moved->tiles()), ElementsAre("overview", "overview layer"));
  EXPECT_THAT(Ids(moved->overviewTiles()), IsEmpty());
}

TEST_F(OverviewInfillTest, UnselectedObjectWithDifferentRevisionUsesOverview) {
  const auto unselected =
      CapturedPresentation::Capture(app_.document().document(), Identity(app_, 2), {});
  ASSERT_THAT(unselected->pose(entity_), Eq(std::nullopt));
  auto pressed = InputAt(Vector2d(30, 25));
  pressed.desired = tool_.activeDragPreview();
  ASSERT_THAT(pressed.desired.has_value(), IsTrue());
  ++pressed.desired->contentIdentity.documentRevision;
  ASSERT_THAT(unselected->identity().documentRevision,
              Ne(pressed.desired->contentIdentity.documentRevision));
  const auto frame =
      FramePresentation::Build(Resources(unselected, unselected, 50.0), pressed).frame;
  ASSERT_THAT(frame, testing::NotNull());
  EXPECT_THAT(Ids(frame->tiles()), ElementsAre("overview", "overview layer"));
  EXPECT_THAT(Ids(frame->overviewTiles()), IsEmpty());
}

TEST_F(OverviewInfillTest, UnselectedObjectWithoutStartPoseUsesOverview) {
  const auto unselected =
      CapturedPresentation::Capture(app_.document().document(), Identity(app_, 2), {});
  ASSERT_THAT(unselected->pose(entity_), Eq(std::nullopt));
  auto pressed = InputAt(Vector2d(30, 25));
  pressed.desired = tool_.activeDragPreview();
  ASSERT_THAT(pressed.desired.has_value(), IsTrue());
  pressed.desired->startPoses.clear();
  const auto frame =
      FramePresentation::Build(Resources(unselected, unselected, 50.0), pressed).frame;
  ASSERT_THAT(frame, testing::NotNull());
  EXPECT_THAT(Ids(frame->tiles()), ElementsAre("overview", "overview layer"));
  EXPECT_THAT(Ids(frame->overviewTiles()), IsEmpty());
}

TEST_F(OverviewInfillTest, OneMovedObjectOfSeveralHidesTheActiveTiles) {
  EditorApp app;
  ASSERT_THAT(
      app.loadFromString(R"(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
    <rect id="rect" x="10" y="10" width="20" height="20"/>
    <rect id="peer" x="20" y="10" width="20" height="20"/>
  </svg>)"),
      IsTrue());
  app.setSelection(std::vector<svg::SVGElement>{*app.document().document().querySelector("#rect"),
                                                *app.document().document().querySelector("#peer")});
  const auto capture = Capture(app, 1);
  ASSERT_THAT(capture->poses(), SizeIs(2));
  const auto layers = [&](const std::string& id) {
    std::vector<GlTextureCache::TileView> tiles;
    for (const auto& pose : capture->poses()) {
      tiles.push_back(RectTile(pose.entity, tiles.empty() ? 10 : 20, 0));
      tiles.back().id = id;
    }
    return tiles;
  };
  const auto resources = FramePresentationTestAccess::resources(
      capture, layers("active"),
      {.activeTilesViewportBounded = true,
       .activeRasterDocumentRect = Box2d::FromXYWH(0, 0, 50, 50)},
      capture, layers("overview"));

  auto input = InputAt(Vector2d(30, 25));
  input.documentIdentity = Identity(app, 0);
  input.selection = capture->selection();
  input.desired = SelectTool::ActiveDragPreview{.entity = capture->poses().front().entity,
                                                .contentIdentity = capture->identity(),
                                                .poses = capture->poses(),
                                                .startPoses = capture->poses()};
  const auto resting = FramePresentation::Build(resources, input).frame;
  ASSERT_THAT(resting, testing::NotNull());
  EXPECT_THAT(Ids(resting->tiles()), ElementsAre("active", "active"));

  auto& last = input.desired->poses.back();
  last.documentFromElement = last.documentFromElement * Transform2d::Translate(5, 0);
  const auto moved = FramePresentation::Build(resources, input).frame;
  ASSERT_THAT(moved, testing::NotNull());
  EXPECT_THAT(Ids(moved->tiles()), ElementsAre("overview", "overview"));
  EXPECT_THAT(Ids(moved->overviewTiles()), IsEmpty());
  EXPECT_THAT(RectPositions(*moved), ElementsAre(10.0, 25.0));
}

TEST_F(OverviewInfillTest, HiddenLayersAreLeftOutOfBothParts) {
  auto input = InputAt(Vector2d(30, 25));
  input.suppressedLayerEntity = entity_;
  const auto frame = FramePresentation::Build(resources_, input).frame;
  ASSERT_THAT(frame, testing::NotNull());
  EXPECT_THAT(Ids(frame->tiles()), ElementsAre("active"));
  EXPECT_THAT(Ids(frame->overviewTiles()), ElementsAre("overview"));
}

TEST(FramePresentationTest, CompleteActiveRasterNeverSamplesStaleOverviewAfterPanOrZoomOut) {
  EditorApp app;
  ASSERT_THAT(app.loadFromString(kRect), IsTrue());
  const auto rect = app.document().document().querySelector("#rect");
  ASSERT_THAT(rect, testing::Optional(testing::_));
  app.setSelection(*rect);
  SelectTool tool;
  const auto old = Capture(app, 1);
  app.document().applyMutation(
      EditorCommand::SetTransformCommand(*rect, Transform2d::Translate(2, 0)));
  ASSERT_THAT(app.flushFrame(), IsTrue());
  const auto current = Capture(app, 2);
  ASSERT_THAT(current->identity().sameScene(old->identity()), testing::IsFalse());
  const Entity entity = current->selection().front();
  const PresentationCoverageDiagnostics coverage{
      .activeTilesViewportBounded = true,
      .overviewInfillAvailable = true,
      .activeRasterDocumentRect = Box2d::FromXYWH(0, 0, 50, 50),
      .overviewRasterDocumentRect = Box2d::FromXYWH(0, 0, 100, 100),
  };
  const auto resources = FramePresentationTestAccess::resources(
      current, {RectTile(entity, 12, 0)}, coverage, old, {RectTile(entity, 10, 0)});
  auto input = Input(app, tool, 1);
  input.viewport.zoom = 1.0;
  input.viewport.paneSize = Vector2d(50, 50);
  input.viewport.panDocPoint = Vector2d(25, 25);
  input.viewport.panScreenPoint = Vector2d(25, 25);
  input.paneClipRect = Box2d::FromXYWH(0, 0, 50, 50);
  const auto shown = FramePresentation::Build(resources, input).frame;
  ASSERT_THAT(shown, testing::NotNull());
  EXPECT_THAT(shown->usesOverviewRaster(), testing::IsFalse());
  EXPECT_THAT(shown->identity().sameScene(current->identity()), IsTrue());

  const auto expectRefusal = [&] {
    EXPECT_THAT(FramePresentation::CaptureForFrame(resources, input), testing::IsNull());
    const auto outcome = FramePresentation::Build(resources, input, nullptr, shown);
    EXPECT_THAT(outcome.frame, testing::IsNull());
    EXPECT_THAT(outcome.failure, testing::Eq(FramePresentationFailure::MissingOverview));
    EXPECT_THAT(shown->usesOverviewRaster(), testing::IsFalse());
    EXPECT_THAT(shown->identity().sameScene(current->identity()), IsTrue());
  };
  input.viewport.panDocPoint = Vector2d(60, 25);
  expectRefusal();
  input.viewport.panDocPoint = Vector2d(25, 25);
  input.viewport.zoom = 0.5;
  expectRefusal();
}

TEST(FramePresentationTest, CompleteRasterWithoutTilesPresentsOnlyWhereItCoversThePane) {
  EditorApp app;
  ASSERT_THAT(app.loadFromString(kRect), IsTrue());
  SelectTool tool;
  const RenderResult::CompositedPreview empty{.completeWithoutTiles = true};
  EditorRasterViewport raster{.documentRect = Box2d::FromXYWH(0, 0, 100, 100),
                              .outputSizePx = Vector2i(100, 100),
                              .semanticCanvasSizePx = Vector2i(100, 100)};
  GlTextureCache cache;
  ASSERT_THAT(cache.uploadCompositedOverview(empty, raster, Capture(app, 1)), IsTrue());
  app.document().document().querySelector("#rect")->setAttribute("x", "5000");
  const auto current = Capture(app, 2);
  raster.documentRect = Box2d::FromXYWH(0, 0, 50, 50);
  raster.viewportBounded = true;
  ASSERT_THAT(cache.uploadComposited(empty, raster, nullptr, current), IsTrue());

  auto input = Input(app, tool, 1);
  input.viewport.zoom = 1.0;
  input.viewport.paneSize = Vector2d(50, 50);
  input.viewport.panDocPoint = Vector2d(25, 25);
  input.viewport.panScreenPoint = Vector2d(25, 25);
  input.paneClipRect = Box2d::FromXYWH(0, 0, 50, 50);
  const auto shown = FramePresentation::Build(cache.presentationResources(), input).frame;
  ASSERT_THAT(shown, testing::NotNull());
  EXPECT_THAT(shown->identity(), Eq(current->identity()));
  EXPECT_THAT(shown->usesOverviewRaster(), testing::IsFalse());

  input.viewport.panDocPoint = Vector2d(60, 25);
  const auto outside = FramePresentation::Build(cache.presentationResources(), input);
  EXPECT_THAT(outside.frame, testing::IsNull());
  EXPECT_THAT(outside.failure, Eq(FramePresentationFailure::MissingOverview))
      << "an empty raster says nothing about the document outside it";
}

TEST(FramePresentationTest, IncompatibleOverviewCannotPublishAnEmptyPrimaryFrame) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kRect));
  SelectTool tool;
  const auto oldCapture = Capture(app, 1);
  app.document().document().setCanvasSize(200, 200);
  const auto newCapture = Capture(app, 2);
  ASSERT_NE(oldCapture->canvasSize(), newCapture->canvasSize());
  const auto tile = RectTile(entt::null, 10, 0);
  const auto resources =
      FramePresentationTestAccess::resources(oldCapture, {}, {}, newCapture, {tile});
  auto input = Input(app, tool, 1);
  input.documentIdentity = newCapture->identity();
  EXPECT_EQ(FramePresentation::CaptureForFrame(resources, input), nullptr);
  const auto outcome = FramePresentation::Build(resources, input);
  EXPECT_EQ(outcome.frame, nullptr);
  EXPECT_EQ(outcome.failure, FramePresentationFailure::MissingOverview);
  const auto paired =
      FramePresentationTestAccess::resources(newCapture, {}, {}, newCapture, {tile});
  const auto frame = FramePresentation::Build(paired, input).frame;
  ASSERT_NE(frame, nullptr);
  EXPECT_EQ(frame->identity(), newCapture->identity());
  EXPECT_THAT(frame->tiles(), SizeIs(1));
}

TEST(FramePresentationTest, QueuedResizeSharesPathBoundsAndTileTransform) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kRect));
  app.setSelection(*app.document().document().querySelector("#rect"));
  SelectTool tool;
  tool.onMouseDown(app, Vector2d(30, 30), MouseModifiers{});
  const auto capture = Capture(app, 1);
  const auto resources = FramePresentationTestAccess::resources(
      capture, {RectTile(capture->selection().front(), 10, 0)});
  tool.onMouseMove(app, Vector2d(40, 50), true);
  ASSERT_TRUE(app.document().hasPendingMutations());
  auto input = Input(app, tool, 1);
  ASSERT_TRUE(input.desired.has_value());
  const auto frame = FramePresentation::Build(resources, input).frame;
  ASSERT_NE(frame, nullptr);
  ASSERT_TRUE(frame->followsPointer());
  const auto expected =
      input.desired->documentFromCachedDocument.transformBox(Box2d::FromXYWH(10, 10, 20, 20));
  EXPECT_EQ(frame->chrome().paths.front().pathDoc.bounds(), expected);
  const auto& tile = frame->tiles().front();
  EXPECT_EQ(tile.documentFromCachedDocument.transformBox(
                Box2d(tile.canvasOffsetDoc, tile.canvasOffsetDoc + tile.bitmapDimsDoc)),
            expected);
  ASSERT_TRUE(frame->chrome().orientedBoundsDoc.has_value());
  const auto& corners = frame->chrome().orientedBoundsDoc->cornersDoc;
  EXPECT_EQ(corners.front(), expected.topLeft);
  EXPECT_EQ(corners[2], expected.bottomRight);
}

TEST(FramePresentationTest, ProjectionRequiresRendererOwnershipCertificate) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kRect));
  SelectTool tool;
  tool.onMouseDown(app, Vector2d(15, 15), MouseModifiers{});
  const auto capture = CapturedPresentation::Capture(app.document().document(), Identity(app, 1),
                                                     app.selectedElements());
  const auto resources = FramePresentationTestAccess::resources(
      capture, {RectTile(capture->selection().front(), 10, 0)});
  tool.onMouseMove(app, Vector2d(35, 15), true);
  const auto frame = FramePresentation::Build(resources, Input(app, tool, 1)).frame;
  ASSERT_NE(frame, nullptr);
  EXPECT_FALSE(frame->followsPointer());
  ExpectRectAt(*frame, 10);
}

TEST(FramePresentationTest, SolidPenReplacementCarriesMatchingPaintAndChrome) {
  EditorApp app;
  ASSERT_TRUE(
      app.loadFromString(R"(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
    <path id="path" d="M10 10 L30 10 L30 30 Z" fill="red"/></svg>)"));
  auto path = *app.document().document().querySelector("#path");
  app.setSelection(path);
  SelectTool tool;
  const Entity entity = path.entity();
  const std::array independent{entity};
  const auto capture = CapturedPresentation::Capture(app.document().document(), Identity(app, 1),
                                                     app.selectedElements(), {}, independent,
                                                     app.selectedElements());
  const auto resources = FramePresentationTestAccess::resources(capture, {RectTile(entity, 10, 0)});
  path.setAttribute("d", "M10 10 L60 10 L60 30 Z");
  const auto replacement = CapturedPresentation::Capture(app.document().document(),
                                                         Identity(app, 2), app.selectedElements(),
                                                         {}, independent, {}, std::nullopt, path);
  auto input = Input(app, tool, 1);
  input.detail = SelectionChromeDetail::PathOutlinesOnly;
  input.livePathReplacement = replacement;
  input.decorations.sourceHover = {entity};
  const auto frame = FramePresentation::Build(resources, input).frame;
  ASSERT_NE(frame, nullptr);
  ASSERT_TRUE(frame->replacementPaint().has_value());
  ASSERT_TRUE(frame->replacementPaint()->livePathPreview.has_value());
  ASSERT_THAT(frame->chrome().paths, SizeIs(1));
  EXPECT_EQ(frame->replacementPaint()->livePathPreview->pathDoc,
            frame->chrome().paths.front().pathDoc);
  EXPECT_EQ(frame->chrome().paths.front().pathDoc.bounds(), Box2d::FromXYWH(10, 10, 50, 20));
  EXPECT_FALSE(frame->chrome().livePathPreview.has_value());
  ASSERT_THAT(frame->chrome().hoverPaths, SizeIs(1));
  EXPECT_EQ(frame->chrome().hoverPaths.front().pathDoc,
            frame->replacementPaint()->livePathPreview->pathDoc);
  input.includeChrome = false;
  input.frameId++;
  const auto artworkOnly = FramePresentation::Build(resources, input).frame;
  ASSERT_NE(artworkOnly, nullptr);
  EXPECT_TRUE(artworkOnly->replacementPaint().has_value());
  EXPECT_FALSE(artworkOnly->chromeEnabled());
  EXPECT_THAT(artworkOnly->selectionBounds(), SizeIs(1));
}

TEST(FramePresentationTest, CssOwnedPenGeometryKeepsComputedPresentationUntilStyleRemoval) {
  EditorApp app;
  ASSERT_THAT(app.loadFromString(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
      <path id="path" d="M10 10 L30 10 L30 30 Z" fill="red"
            style="d: 'M40 40 L60 40 L60 60 Z'"/>
    </svg>)svg"),
              IsTrue());
  auto path = app.document().document().querySelector("#path");
  ASSERT_THAT(path, Ne(std::nullopt));
  app.setSelection(*path);
  SelectTool tool;
  const Entity entity = path->entity();
  const std::array independent{entity};
  const auto capture = CapturedPresentation::Capture(app.document().document(), Identity(app, 1),
                                                     app.selectedElements(), {}, independent,
                                                     app.selectedElements());
  const auto resources = FramePresentationTestAccess::resources(capture, {RectTile(entity, 40, 0)});
  const Path latest =
      PathBuilder().moveTo({10, 10}).lineTo({80, 10}).lineTo({80, 30}).closePath().build();
  auto input = Input(app, tool, 1);
  input.detail = SelectionChromeDetail::PathOutlinesOnly;
  input.penPathGeometryLocal = std::make_shared<const Path>(latest);
  input.pendingDocumentMutations = true;
  input.livePathReplacement = CapturedPresentation::Capture(
      app.document().document(), Identity(app, 2), app.selectedElements(), {}, independent, {},
      std::nullopt, *path);
  const auto cssFrame = FramePresentation::Build(resources, input).frame;
  ASSERT_THAT(cssFrame, Ne(nullptr));
  EXPECT_THAT(cssFrame->replacementPaint(), Eq(std::nullopt));
  ASSERT_THAT(cssFrame->chrome().paths, SizeIs(1));
  EXPECT_THAT(cssFrame->chrome().paths.front().pathDoc.bounds(),
              Eq(Box2d::FromXYWH(40, 40, 20, 20)));

  path->setStyle("");
  ++input.frameId;
  input.livePathReplacement = CapturedPresentation::Capture(
      app.document().document(), Identity(app, 3), app.selectedElements(), {}, independent, {},
      std::nullopt, *path);
  const auto attributeFrame = FramePresentation::Build(resources, input).frame;
  ASSERT_THAT(attributeFrame, Ne(nullptr));
  ASSERT_THAT(attributeFrame->replacementPaint(), Ne(std::nullopt));
  EXPECT_THAT(attributeFrame->replacementPaint()->livePathPreview->pathDoc, Eq(latest));
  EXPECT_THAT(path->getAttribute("d"), testing::Optional(RcString("M10 10 L30 10 L30 30 Z")));

  path->setStyle("d: 'M40 40 L60 40 L60 60 Z'");
  ++input.frameId;
  input.livePathReplacement = CapturedPresentation::Capture(
      app.document().document(), Identity(app, 4), app.selectedElements(), {}, independent, {},
      std::nullopt, *path);
  const auto restoredCssFrame = FramePresentation::Build(resources, input).frame;
  ASSERT_THAT(restoredCssFrame, Ne(nullptr));
  EXPECT_THAT(restoredCssFrame->replacementPaint(), Eq(std::nullopt));
  ASSERT_THAT(restoredCssFrame->chrome().paths, SizeIs(1));
  EXPECT_THAT(restoredCssFrame->chrome().paths.front().pathDoc.bounds(),
              Eq(Box2d::FromXYWH(40, 40, 20, 20)));
}

TEST(FramePresentationTest, LatestPenGeometryUsesOwningPaintAndFullCapturedTransform) {
  EditorApp app;
  ASSERT_TRUE(
      app.loadFromString(R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
    <path id="path" transform="matrix(-1 .2 .4 2 70 5)" d="M10 10 L30 10 L30 30 Z" fill="red"/>
    </svg>)svg"));
  const auto path = *app.document().document().querySelector("#path");
  app.setSelection(path);
  SelectTool tool;
  const Entity entity = path.entity();
  const std::array independent{entity};
  const auto capture = CapturedPresentation::Capture(app.document().document(), Identity(app, 1),
                                                     app.selectedElements(), {}, independent,
                                                     app.selectedElements());
  const auto resources = FramePresentationTestAccess::resources(capture, {RectTile(entity, 10, 0)});
  const auto replacement = CapturedPresentation::Capture(app.document().document(),
                                                         Identity(app, 2), app.selectedElements(),
                                                         {}, independent, {}, std::nullopt, path);
  const Path latest = PathBuilder().moveTo({10, 10}).curveTo({20, 60}, {40, 20}, {60, 30}).build();
  auto input = Input(app, tool, 1);
  input.livePathReplacement = replacement;
  input.penPathGeometryLocal = std::make_shared<const Path>(latest);
  input.pendingDocumentMutations = true;
  input.decorations.sourceHover = {entity};
  const auto frame = FramePresentation::Build(resources, input).frame;
  ASSERT_NE(frame, nullptr);
  ASSERT_THAT(frame->replacementPaint(), testing::Ne(std::nullopt));
  const Path expected = latest.transformed(replacement->pose(entity)->documentFromElement);
  EXPECT_THAT(frame->replacementPaint()->livePathPreview->pathDoc, testing::Eq(expected));
  ASSERT_THAT(frame->chrome().paths, SizeIs(1));
  EXPECT_THAT(frame->chrome().paths.front().pathDoc, testing::Eq(expected));
  ASSERT_THAT(frame->chrome().hoverPaths, SizeIs(1));
  EXPECT_THAT(frame->chrome().hoverPaths.front().pathDoc, testing::Eq(expected));
  EXPECT_THAT(path.getAttribute("d"), testing::Optional(RcString("M10 10 L30 10 L30 30 Z")));

  input.frameId++;
  input.livePathReplacement.reset();
  const auto missing = FramePresentation::Build(resources, input).frame;
  ASSERT_NE(missing, nullptr);
  EXPECT_THAT(missing->replacementPaint(), testing::Eq(std::nullopt));
  input.frameId++;
  auto wrongIdentity = Identity(app, 3);
  ++wrongIdentity.documentGeneration;
  input.livePathReplacement = CapturedPresentation::Capture(
      app.document().document(), wrongIdentity, app.selectedElements(), {}, independent, {},
      std::nullopt, path);
  const auto wrongDocument = FramePresentation::Build(resources, input).frame;
  ASSERT_NE(wrongDocument, nullptr);
  EXPECT_THAT(wrongDocument->replacementPaint(), testing::Eq(std::nullopt));
}

TEST(FramePresentationTest, FrameCameraAndGeometryIgnoreLaterUiChanges) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kRect));
  SelectTool tool;
  tool.onMouseDown(app, Vector2d(15, 15), MouseModifiers{});
  const auto capture = Capture(app, 1);
  const auto resources = FramePresentationTestAccess::resources(
      capture, {RectTile(capture->selection().front(), 10, 0)});
  auto input = Input(app, tool, 1);
  const auto frame = FramePresentation::Build(resources, input).frame;
  ASSERT_NE(frame, nullptr);
  input.viewport.zoom = 7;
  input.viewport.panScreenPoint = Vector2d(400, 300);
  tool.onMouseMove(app, Vector2d(50, 60), true);
  ASSERT_TRUE(app.flushFrame());
  ExpectRectAt(*frame, 10);
  EXPECT_EQ(frame->framebufferFromDocument(Vector2d(2, 2)).transformPosition(Vector2d(10, 10)),
            Vector2d(38.6, 38.6));
}

TEST(FramePresentationTest, NestedEffectsAndUnknownPaintRequireRasterization) {
  for (const std::string_view content :
       {R"svg(<g filter="url(#blur)"><rect x="10" y="10" width="20" height="20"/></g>)svg",
        R"(<image x="10" y="10" width="20" height="20" href="missing.png"/>)",
        R"(<use href="#shape"/>)"}) {
    EditorApp app;
    const std::string source =
        std::string(R"(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
        <defs><filter id="blur"><feGaussianBlur stdDeviation="5"/></filter>
        <rect id="shape" x="10" y="10" width="20" height="20"/></defs><g id="selected">)") +
        std::string(content) + "</g></svg>";
    ASSERT_TRUE(app.loadFromString(source));
    app.setSelection(*app.document().document().querySelector("#selected"));
    const auto captured = Capture(app, 1);
    ASSERT_NE(captured, nullptr);
    EXPECT_FALSE(captured->canProject(captured->selection().front())) << content;
  }
}

TEST(FramePresentationTest, NonzeroViewBoxAndTransformedParentUseOneDocumentSpace) {
  EditorApp app;
  ASSERT_TRUE(
      app.loadFromString(R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100"
      viewBox="100 200 100 100"><g transform="translate(5 7)">
      <rect id="rect" x="110" y="210" width="20" height="20"/></g></svg>)svg"));
  app.setSelection(*app.document().document().querySelector("#rect"));
  SelectTool tool;
  const auto captured = Capture(app, 1);
  ASSERT_EQ(captured->objects().front().chrome.paths.front().pathDoc.bounds(),
            Box2d::FromXYWH(115, 217, 20, 20));
  auto tile = RectTile(captured->selection().front(), 15, 0);
  tile.canvasOffsetDoc.y = 17;
  const auto resources = FramePresentationTestAccess::resources(captured, {tile});
  auto input = Input(app, tool, 1);
  input.viewport.documentViewBox = Box2d::FromXYWH(100, 200, 100, 100);
  input.viewport.panDocPoint = Vector2d(100, 200);
  input.desired = SelectTool::ActiveDragPreview{.entity = captured->selection().front(),
                                                .contentIdentity = captured->identity(),
                                                .poses = captured->poses(),
                                                .startPoses = captured->poses()};
  input.desired->poses.front().documentFromElement =
      captured->poses().front().documentFromElement * Transform2d::Translate(7, 11);
  const auto frame = FramePresentation::Build(resources, input).frame;
  ASSERT_NE(frame, nullptr);
  EXPECT_TRUE(frame->followsPointer());
  EXPECT_EQ(frame->chrome().paths.front().pathDoc.bounds(), Box2d::FromXYWH(122, 228, 20, 20));
  const auto& placed = frame->tiles().front();
  const auto quad = ComputePresentedTileQuad(
      PresentedFrameTileGeometry{.canvasOffsetDoc = placed.canvasOffsetDoc,
                                 .bitmapDimsDoc = placed.bitmapDimsDoc,
                                 .documentFromCachedDocument = placed.documentFromCachedDocument},
      frame->framebufferFromDocument(Vector2d(1, 1)), std::nullopt);
  ASSERT_TRUE(quad.has_value());
  EXPECT_NEAR(quad->topLeft.x, 22 * 1.93, 1e-8);
  EXPECT_NEAR(quad->topLeft.y, 28 * 1.93, 1e-8);
}

TEST(FramePresentationTest, MultipleObjectsKeepDistinctCapturedPoses) {
  EditorApp app;
  ASSERT_TRUE(
      app.loadFromString(R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
    <g transform="translate(5 0)"><rect id="a" x="10" y="10" width="20" height="20"/></g>
    <g transform="translate(20 0)"><rect id="b" x="30" y="10" width="20" height="20"/></g></svg>)svg"));
  app.setSelection(std::vector<svg::SVGElement>{*app.document().document().querySelector("#a"),
                                                *app.document().document().querySelector("#b")});
  SelectTool tool;
  const auto capture = Capture(app, 1);
  ASSERT_THAT(capture->poses(), SizeIs(2));
  const auto resources = FramePresentationTestAccess::resources(
      capture,
      {RectTile(capture->selection()[0], 15, 0), RectTile(capture->selection()[1], 50, 0)});
  auto input = Input(app, tool, 1);
  input.desired = SelectTool::ActiveDragPreview{.entity = capture->selection().front(),
                                                .contentIdentity = capture->identity(),
                                                .poses = capture->poses(),
                                                .startPoses = capture->poses()};
  for (auto& pose : input.desired->poses) {
    pose.documentFromElement = pose.documentFromElement * Transform2d::Translate(10, 5);
  }
  const auto frame = FramePresentation::Build(resources, input).frame;
  ASSERT_NE(frame, nullptr);
  EXPECT_TRUE(frame->followsPointer());
  ASSERT_THAT(frame->chrome().paths, SizeIs(2));
  EXPECT_EQ(frame->chrome().paths[0].pathDoc.bounds(), Box2d::FromXYWH(25, 15, 20, 20));
  EXPECT_EQ(frame->chrome().paths[1].pathDoc.bounds(), Box2d::FromXYWH(60, 15, 20, 20));
  EXPECT_EQ(frame->poses()[0].documentFromElement.translation(), Vector2d(15, 5));
  EXPECT_EQ(frame->poses()[1].documentFromElement.translation(), Vector2d(30, 5));
}

TEST(FramePresentationTest, HeldScaleCanCrossZeroUsingItsNonsingularCapture) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kRect));
  app.setSelection(*app.document().document().querySelector("#rect"));
  SelectTool tool;
  const auto capture = Capture(app, 1);
  const auto resources = FramePresentationTestAccess::resources(
      capture, {RectTile(capture->selection().front(), 10, 0)});
  auto input = Input(app, tool, 1);
  input.desired = SelectTool::ActiveDragPreview{.entity = capture->selection().front(),
                                                .contentIdentity = capture->identity(),
                                                .poses = capture->poses(),
                                                .startPoses = capture->poses()};
  input.desired->poses.front().documentFromElement =
      Transform2d::Translate(-20, -20) * Transform2d::Scale(0.0) * Transform2d::Translate(20, 20);
  const auto collapsed = FramePresentation::Build(resources, input).frame;
  ASSERT_NE(collapsed, nullptr);
  EXPECT_TRUE(collapsed->followsPointer());
  input.frameId++;
  input.desired->poses.front().documentFromElement = Transform2d::Translate(-20, -20) *
                                                     Transform2d::Scale(Vector2d(-1, 1)) *
                                                     Transform2d::Translate(20, 20);
  const auto mirrored = FramePresentation::Build(resources, input, nullptr, collapsed).frame;
  ASSERT_NE(mirrored, nullptr);
  EXPECT_TRUE(mirrored->followsPointer());
  EXPECT_EQ(mirrored->chrome().paths.front().pathDoc.bounds(), Box2d::FromXYWH(10, 10, 20, 20));
  EXPECT_TRUE(FinitePresentationTransform(mirrored->tiles().front().documentFromCachedDocument));
}

TEST(FramePresentationTest, TextGeometryRequiresMatchingDocumentFontAndLayoutIdentity) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kRect));
  app.setSelection(*app.document().document().querySelector("#rect"));
  const auto scene = Capture(app, 1);
  const CapturedPresentation::TextEditing measured{
      .identity = scene->identity(),
      .canvasSize = scene->canvasSize(),
      .subject = scene->selection().front(),
      .caret = SelectionChromeSnapshot::TextCaret{Vector2d(10, 10), Vector2d(10, 30)}};
  const auto withText = [&](const CapturedPresentation::TextEditing& text) {
    return CapturedPresentation::Capture(app.document().document(), scene->identity(),
                                         app.selectedElements(), {}, {}, {}, std::nullopt,
                                         std::nullopt, text);
  };
  ASSERT_TRUE(withText(measured)->textEditing().has_value());
  auto otherDocument = measured;
  ++otherDocument.identity.documentGeneration;
  EXPECT_FALSE(withText(otherDocument)->textEditing().has_value());
  auto otherFont = measured;
  ++otherFont.identity.fontResourceRevision;
  EXPECT_FALSE(withText(otherFont)->textEditing().has_value());
  auto otherLayout = measured;
  ++otherLayout.canvasSize.x;
  EXPECT_FALSE(withText(otherLayout)->textEditing().has_value());
}

}  // namespace
// A queued render captures the document when its worker acquires it, so an edit that flushes first
// leaves pixels of a later revision under the version its request named. The annotation measured
// at that captured revision, not the newest one, describes those pixels.
TEST(FramePresentationTest, TextChromeUsesAnnotationMeasuredAtTheCapturedRevision) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kRect));
  app.setSelection(*app.document().document().querySelector("#rect"));
  const auto raster = Capture(app, 1);
  ASSERT_THAT(raster, Ne(nullptr));
  const std::array<Vector2d, 4> capturedFrame{Vector2d(10, 10), Vector2d(30, 10), Vector2d(30, 30),
                                              Vector2d(10, 30)};
  const auto annotation = [&](std::uint64_t versionsAhead, std::uint64_t revisionsAhead) {
    CapturedPresentation::TextEditing text{.identity = raster->identity(),
                                           .canvasSize = raster->canvasSize(),
                                           .subject = raster->selection().front(),
                                           .frame = capturedFrame};
    text.identity.version += versionsAhead;
    text.identity.documentRevision += revisionsAhead;
    return text;
  };
  SelectTool tool;
  const auto build = [&](std::vector<CapturedPresentation::TextEditing> measured) {
    FramePresentationInput input = Input(app, tool, 1);
    input.detail = SelectionChromeDetail::EditingChromeOnly;
    input.decorations.textEditing = annotation(2, 2);
    input.decorations.measuredTextEditing = std::move(measured);
    return FramePresentation::Build(FramePresentationTestAccess::resources(
                                        raster, {RectTile(raster->selection().front(), 10.0, 0.0)}),
                                    input)
        .frame;
  };

  // The request named the posted version; the pixels show the next keystroke's revision.
  const auto matching = build({annotation(1, 0), annotation(2, 2)});
  ASSERT_THAT(matching, Ne(nullptr));
  EXPECT_THAT(matching->chrome().textFrameCornersDoc, Eq(std::optional(capturedFrame)));

  const auto unmatched = build({annotation(1, 1), annotation(2, 2)});
  EXPECT_THAT(unmatched, Eq(nullptr));
}

TEST(FramePresentationTest, UnmeasuredTextRevisionCannotReplaceACompleteEditingFrame) {
  EditorApp app;
  ASSERT_THAT(app.loadFromString(kRect), IsTrue());
  auto subject = app.document().document().querySelector("#rect");
  ASSERT_THAT(subject, testing::Optional(testing::_));
  app.setSelection(*subject);
  SelectTool tool;
  const std::array<Vector2d, 4> box{Vector2d(10, 10), Vector2d(30, 10), Vector2d(30, 30),
                                    Vector2d(10, 30)};
  const auto baseline = Capture(app, 1);
  ASSERT_THAT(baseline, Ne(nullptr));
  const CapturedPresentation::TextEditing measured{.identity = baseline->identity(),
                                                   .canvasSize = baseline->canvasSize(),
                                                   .subject = baseline->selection().front(),
                                                   .frame = box};
  auto input = Input(app, tool, 1);
  input.detail = SelectionChromeDetail::EditingChromeOnly;
  input.decorations.textEditing = measured;
  input.decorations.measuredTextEditing = {measured};
  const auto resources = [&](const auto& capture) {
    return FramePresentationTestAccess::resources(
        capture, {RectTile(capture->selection().front(), capture == baseline ? 10.0 : 12.0, 0.0)});
  };
  const auto previous = FramePresentation::Build(resources(baseline), input).frame;
  ASSERT_THAT(previous, Ne(nullptr));
  EXPECT_THAT(previous->chrome().textFrameCornersDoc, Eq(std::optional(box)));

  // The worker consumes an edit that has not yet supplied a measured annotation.
  subject->setAttribute("x", "12");
  const auto unmeasured = Capture(app, 2);
  ASSERT_THAT(unmeasured, Ne(nullptr));
  ASSERT_THAT(unmeasured->identity().documentRevision, Ne(measured.identity.documentRevision));
  ASSERT_THAT(unmeasured->textEditing(), Eq(std::nullopt));
  input.documentIdentity = unmeasured->identity();
  input.frameId = 2;
  const auto incomplete = FramePresentation::Build(resources(unmeasured), input, nullptr, previous);
  EXPECT_THAT(incomplete.frame, Eq(nullptr));
  EXPECT_THAT(incomplete.failure, Eq(FramePresentationFailure::MissingTextEditingGeometry));
  EXPECT_THAT(previous->chrome().textFrameCornersDoc, Eq(std::optional(box)));

  // A later measurement permits the matching pixels and chrome to advance together.
  auto recovered = measured;
  recovered.identity = unmeasured->identity();
  const std::array<Vector2d, 4> changedBox{Vector2d(12, 10), Vector2d(32, 10), Vector2d(32, 30),
                                           Vector2d(12, 30)};
  recovered.frame = changedBox;
  input.decorations.textEditing = recovered;
  input.decorations.measuredTextEditing.push_back(recovered);
  input.frameId = 3;
  const auto complete = FramePresentation::Build(resources(unmeasured), input, nullptr, previous);
  ASSERT_THAT(complete.frame, Ne(nullptr));
  EXPECT_THAT(complete.failure, Eq(FramePresentationFailure::None));
  EXPECT_THAT(complete.frame->identity(), Eq(unmeasured->identity()));
  EXPECT_THAT(complete.frame->chrome().textFrameCornersDoc, Eq(std::optional(changedBox)));
}

TEST(FramePresentationTest, TextEditingHoldRequiresTheSameSessionResourcesAndCamera) {
  EditorApp app;
  ASSERT_THAT(app.loadFromString(kRect), IsTrue());
  auto subject = app.document().document().querySelector("#rect");
  ASSERT_THAT(subject, testing::Optional(testing::_));
  app.setSelection(*subject);
  SelectTool tool;
  const auto capture = Capture(app, 1);
  ASSERT_THAT(capture, Ne(nullptr));
  auto input = Input(app, tool, 1);
  input.detail = SelectionChromeDetail::EditingChromeOnly;
  input.documentIdentity = capture->identity();
  input.decorations.textEditing =
      CapturedPresentation::TextEditing{.identity = capture->identity(),
                                        .canvasSize = capture->canvasSize(),
                                        .subject = capture->selection().front()};
  const auto resources = FramePresentationTestAccess::resources(
      capture, {RectTile(capture->selection().front(), 10, 0)});
  // A blink-off annotation without a frame or selection is still a complete measurement.
  const auto frame = FramePresentation::Build(resources, input).frame;
  ASSERT_THAT(frame, Ne(nullptr));
  EXPECT_THAT(frame->canRetainTextEditingFrame(input, *capture), IsTrue());
  const auto check = [&](auto change) {
    auto incompatible = input;
    change(incompatible);
    EXPECT_THAT(frame->canRetainTextEditingFrame(incompatible, *capture), IsFalse());
  };
  check([](auto& value) { ++value.documentIdentity.documentGeneration; });
  check([](auto& value) { ++value.documentIdentity.fontResourceRevision; });
  check([](auto& value) { ++value.documentIdentity.presentationEpoch; });
  check([](auto& value) { ++value.decorations.textEditing->identity.fontResourceRevision; });
  check([](auto& value) { ++value.decorations.textEditing->canvasSize.x; });
  check([](auto& value) { value.selection.clear(); });
  check([](auto& value) { value.decorations.textEditing->subject = entt::null; });
  check([](auto& value) { value.decorations.textEditing.reset(); });
  check([](auto& value) { value.includeChrome = false; });
  check([](auto& value) { value.detail = SelectionChromeDetail::Full; });
  check([](auto& value) { value.suppressSelectionPixels = true; });
  check([](auto& value) { value.suppressedLayerEntity = value.selection.front(); });
  check([](auto& value) { value.viewport.zoom *= 2; });
  check([](auto& value) { ++value.viewport.panDocPoint.x; });
  check([](auto& value) { ++value.paneClipRect.bottomRight.x; });

  auto nonediting = input;
  nonediting.decorations.textEditing.reset();
  nonediting.detail = SelectionChromeDetail::Full;
  const auto ended = FramePresentation::Build(resources, nonediting, nullptr, frame).frame;
  ASSERT_THAT(ended, Ne(nullptr));
  EXPECT_THAT(ended->chrome().textFrameCornersDoc, Eq(std::nullopt));
  auto contentOnly = input;
  contentOnly.includeChrome = false;
  ++contentOnly.decorations.textEditing->identity.documentRevision;
  EXPECT_THAT(FramePresentation::Build(resources, contentOnly).frame, Ne(nullptr));
  auto otherSelection = input;
  otherSelection.selection.clear();
  ++otherSelection.decorations.textEditing->identity.documentRevision;
  EXPECT_THAT(FramePresentation::Build(resources, otherSelection).frame, Ne(nullptr));
}

TEST(FramePresentationTest, CurrentCommittedCaptureReplacesAnOlderDisplayedOverride) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kRect));
  SelectTool tool;
  tool.onMouseDown(app, Vector2d(15, 15), MouseModifiers{});
  const auto original = Capture(app, 1);
  const Entity entity = original->selection().front();
  const auto resources =
      FramePresentationTestAccess::resources(original, {RectTile(entity, 10, 0)});
  tool.onMouseMove(app, Vector2d(35, 15), true);
  const auto held = FramePresentation::Build(resources, Input(app, tool, 1)).frame;
  ASSERT_NE(held, nullptr);
  ASSERT_TRUE(app.flushFrame());
  tool.onMouseUp(app, Vector2d(35, 15));
  auto element = app.selectedElements().front().cast<svg::SVGGraphicsElement>();
  svg::internal::ClearTransientElementTransform(element);
  element.setTransform(Transform2d::Translate(50, 0));
  const auto current = Capture(app, 2);
  const auto replacement =
      FramePresentationTestAccess::resources(current, {RectTile(entity, 60, 0)});
  auto input = Input(app, tool, 2);
  input.documentIdentity = current->identity();
  input.desired.reset();
  const auto adopted = FramePresentation::Build(replacement, input, nullptr, held).frame;
  ASSERT_NE(adopted, nullptr);
  ExpectRectAt(*adopted, 60);
  EXPECT_THAT(adopted->overrides(), IsEmpty());
}

TEST(FramePresentationTest, FractionalCoverageKeepsCompleteOwnedFamilyUntilPairedReplacement) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kRect));
  SelectTool tool;
  tool.onMouseDown(app, Vector2d(15, 15), MouseModifiers{});
  const auto overview = Capture(app, 1);
  const Entity entity = overview->selection().front();
  tool.onMouseMove(app, Vector2d(35, 15), true);
  ASSERT_TRUE(app.flushFrame());
  const auto active = Capture(app, 2);
  const auto resources = FramePresentationTestAccess::resources(
      active, {RectTile(entity, 10, 20)},
      {.activeTilesViewportBounded = true,
       .overviewInfillAvailable = true,
       .activeRasterDocumentRect = Box2d::FromXYWH(0, 0, 100, 99.98)},
      overview, {RectTile(entity, 10, 0)});
  auto flatTile = RectTile(entt::null, 10, 0);
  flatTile.kind = RenderResult::CompositedTile::Kind::Segment;
  const auto flat = FramePresentationTestAccess::resources(
      active, resources->tiles(), resources->coverage(), overview, {flatTile});
  EXPECT_EQ(FramePresentation::Build(flat, Input(app, tool, 1)).failure,
            FramePresentationFailure::MissingOverview);
  EXPECT_EQ(FramePresentation::Build(resources, Input(app, tool, 1)).failure,
            FramePresentationFailure::MissingOverview);
  const auto complete = FramePresentationTestAccess::resources(overview, {RectTile(entity, 10, 0)});
  auto first = FramePresentation::Build(complete, Input(app, tool, 1)).frame;
  ASSERT_NE(first, nullptr);
  EXPECT_EQ(first->identity().captureId, overview->identity().captureId);
  EXPECT_TRUE(first->followsPointer());
  ExpectRectAt(*first, 30);
  tool.onMouseMove(app, Vector2d(45, 15), true);
  auto second = FramePresentation::Build(complete, Input(app, tool, 2), nullptr, first).frame;
  ASSERT_NE(second, nullptr);
  EXPECT_TRUE(second->followsPointer());
  ExpectRectAt(*second, 40);
  auto idle = Input(app, tool, 3);
  idle.desired.reset();
  EXPECT_EQ(FramePresentation::Build(resources, idle).failure,
            FramePresentationFailure::MissingOverview);
  app.document().document().setCanvasSize(200, 200);
  const auto changedLayout = Capture(app, 3);
  const auto changed = FramePresentationTestAccess::resources(
      changedLayout, {RectTile(entity, 10, 20)}, resources->coverage(), overview,
      resources->overviewTiles());
  EXPECT_EQ(FramePresentation::Build(changed, Input(app, tool, 4)).failure,
            FramePresentationFailure::MissingOverview);
}

TEST(FramePresentationTest, OlderWholeFamilyCannotRewindNewerCommittedFrame) {
  EditorApp app;
  ASSERT_TRUE(
      app.loadFromString(R"(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
    <rect id="rect" x="10" y="10" width="20" height="20"/>
    <rect id="peer" x="60" y="10" width="20" height="20"/>
  </svg>)"));
  app.setSelection(*app.document().document().querySelector("#rect"));
  const auto old = Capture(app, 1);
  auto peer = app.document().document().querySelector("#peer")->cast<svg::SVGGraphicsElement>();
  peer.setTransform(Transform2d::Translate(0, 20));
  const auto current = Capture(app, 2);
  ASSERT_TRUE(old->identity().sameContent(current->identity()));
  ASSERT_LT(old->identity().documentRevision, current->identity().documentRevision);
  SelectTool tool;
  auto input = Input(app, tool, 1);
  input.documentIdentity = current->identity();
  const auto frame =
      FramePresentation::Build(FramePresentationTestAccess::resources(
                                   current, {RectTile(current->selection().front(), 10, 0)}),
                               input)
          .frame;
  ASSERT_NE(frame, nullptr);
  EXPECT_TRUE(frame->overrides().empty());
  EXPECT_FALSE(FramePresentation::CanAdopt(*old, {}, frame.get(), false))
      << "An older complete family can rewind a committed unselected object even without "
         "overrides.";
}

TEST(FramePresentationTest, BuildCannotRewindCommittedPoseWhenPreviousOverridesAreEmpty) {
  EditorApp app;
  ASSERT_THAT(app.loadFromString(kRect), IsTrue());
  const auto rect = app.document().document().querySelector("#rect");
  ASSERT_THAT(rect, testing::Optional(testing::_));
  app.setSelection(*rect);
  const auto old = Capture(app, 1);
  rect->cast<svg::SVGGraphicsElement>().setTransform(Transform2d::Translate(20, 0));
  const auto current = Capture(app, 2);
  ASSERT_LT(old->identity().documentRevision, current->identity().documentRevision);
  SelectTool tool;
  auto input = Input(app, tool, 1);
  input.documentIdentity = current->identity();
  const Entity entity = current->selection().front();
  const auto previous =
      FramePresentation::Build(
          FramePresentationTestAccess::resources(current, {RectTile(entity, 30, 0)}), input)
          .frame;
  ASSERT_THAT(previous, Ne(nullptr));
  ASSERT_THAT(previous->overrides(), IsEmpty());
  ExpectRectAt(*previous, 30);
  input.frameId = 2;
  const auto rejected = FramePresentation::Build(
      FramePresentationTestAccess::resources(old, {RectTile(entity, 10, 0)}), input, nullptr,
      previous);
  EXPECT_THAT(rejected.frame, Eq(nullptr));
  EXPECT_EQ(rejected.failure, FramePresentationFailure::IncompatiblePose);
  ExpectRectAt(*previous, 30);
}

TEST(FramePresentationTest, CapturedPresentationBoundsSourceHoverAcrossOverlappingRoots) {
  std::string svg = R"(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">)";
  for (int i = 0; i < 20; ++i) {
    svg += "<g id=\"g" + std::to_string(i) + "\">";
  }
  for (int r = 0; r < 40; ++r) {
    svg += "<rect x=\"1\" y=\"1\" width=\"5\" height=\"5\"/>";
  }
  for (int i = 0; i < 20; ++i) {
    svg += "</g>";
  }
  svg += "</svg>";

  EditorApp app;
  ASSERT_THAT(app.loadFromString(svg), IsTrue());
  std::vector<svg::SVGElement> overlappingRoots;
  for (int i = 0; i < 20; ++i) {
    auto group = app.document().document().querySelector("#g" + std::to_string(i));
    ASSERT_THAT(group, testing::Optional(testing::_));
    overlappingRoots.push_back(*group);
  }

  const auto capture = CapturedPresentation::Capture(app.document().document(), Identity(app, 1),
                                                     {}, {}, {}, overlappingRoots);
  ASSERT_THAT(capture, Ne(nullptr));
  EXPECT_THAT(capture->adornments(), SizeIs(1));
  std::size_t totalHoverPaths = 0;
  for (const CapturedPresentation::Adornment& adornment : capture->adornments()) {
    totalHoverPaths += adornment.chrome.hoverPaths.size();
  }
  EXPECT_THAT(totalHoverPaths, Eq(40u));
}

TEST(FramePresentationTest, CapturedPresentationBoundsAggregateSourceHoverGeometryPerFrame) {
  std::string svg = R"(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">)";
  svg += R"(<rect id="locked" x="0" y="0" width="10" height="10"/>)";
  svg += R"(<g id="container">)";
  for (int r = 0; r < 700; ++r) {
    svg += "<rect x=\"1\" y=\"1\" width=\"5\" height=\"5\"/>";
  }
  svg += "</g></svg>";

  EditorApp app;
  ASSERT_THAT(app.loadFromString(svg), IsTrue());
  const auto container = app.document().document().querySelector("#container");
  const auto locked = app.document().document().querySelector("#locked");
  ASSERT_THAT(container, testing::Optional(testing::_));
  ASSERT_THAT(locked, testing::Optional(testing::_));

  const std::array hoverRoots{*container};
  const LockedRejectionFlashInput flash{.element = *locked, .intensity = 1.0f};
  const auto capture = CapturedPresentation::Capture(app.document().document(), Identity(app, 1),
                                                     {}, {}, {}, hoverRoots, flash);
  ASSERT_THAT(capture, Ne(nullptr));

  std::size_t sourceHoverAdornments = 0;
  std::size_t totalHoverPaths = 0;
  bool foundLockedFlash = false;
  for (const CapturedPresentation::Adornment& adornment : capture->adornments()) {
    if (adornment.lockedFlash) {
      foundLockedFlash = true;
    } else {
      ++sourceHoverAdornments;
      totalHoverPaths += adornment.chrome.hoverPaths.size();
    }
  }
  EXPECT_THAT(sourceHoverAdornments, testing::Le(CapturedPresentation::kMaxSourceHoverAdornments));
  EXPECT_THAT(totalHoverPaths, testing::Le(CapturedPresentation::kMaxSourceHoverGeometryItems));
  EXPECT_THAT(foundLockedFlash, IsTrue());
}

TEST(FramePresentationTest, CapturedPresentationBoundsGeometryNestedUnderTextHoverRoot) {
  std::string svg = R"(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">)";
  svg += R"(<text id="t">)";
  for (int r = 0; r < 700; ++r) {
    svg += R"(<rect x="1" y="1" width="5" height="5"/>)";
  }
  svg += "</text></svg>";

  EditorApp app;
  ASSERT_THAT(app.loadFromString(svg), IsTrue());
  const auto text = app.document().document().querySelector("#t");
  ASSERT_THAT(text, testing::Optional(testing::_));

  const std::array hoverRoots{*text};
  const auto capture = CapturedPresentation::Capture(app.document().document(), Identity(app, 1),
                                                     {}, {}, {}, hoverRoots);
  ASSERT_THAT(capture, Ne(nullptr));

  std::size_t totalHoverPaths = 0;
  for (const CapturedPresentation::Adornment& adornment : capture->adornments()) {
    totalHoverPaths += adornment.chrome.hoverPaths.size();
  }
  EXPECT_THAT(totalHoverPaths, testing::Gt(0u));
  EXPECT_THAT(totalHoverPaths, testing::Le(CapturedPresentation::kMaxSourceHoverGeometryItems));
}

TEST(FramePresentationTest, CapturedPresentationPartitionsOverlappingHoverRootsByDistinctOwner) {
  constexpr std::string_view kSvg =
      R"(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
    <g id="outer">
      <rect id="outerRect" x="0" y="0" width="10" height="10"/>
      <g id="inner">
        <rect id="innerRect" x="20" y="20" width="10" height="10"/>
      </g>
    </g>
  </svg>)";

  EditorApp app;
  ASSERT_THAT(app.loadFromString(kSvg), IsTrue());
  const auto outer = app.document().document().querySelector("#outer");
  const auto inner = app.document().document().querySelector("#inner");
  ASSERT_THAT(outer, testing::Optional(testing::_));
  ASSERT_THAT(inner, testing::Optional(testing::_));

  const std::array independent{inner->entity()};
  for (const bool outerFirst : {true, false}) {
    const std::array hoverRoots =
        outerFirst ? std::array{*outer, *inner} : std::array{*inner, *outer};
    const auto capture = CapturedPresentation::Capture(app.document().document(), Identity(app, 1),
                                                       {}, {}, independent, hoverRoots);
    ASSERT_THAT(capture, Ne(nullptr));
    ASSERT_THAT(capture->adornments(), SizeIs(2));

    bool sawOuter = false;
    bool sawInner = false;
    for (const CapturedPresentation::Adornment& adornment : capture->adornments()) {
      if (adornment.subject == outer->entity()) {
        sawOuter = true;
        EXPECT_THAT(adornment.owner, Eq(entt::null));
        EXPECT_THAT(adornment.chrome.hoverPaths, SizeIs(1));
      } else if (adornment.subject == inner->entity()) {
        sawInner = true;
        EXPECT_THAT(adornment.owner, Eq(inner->entity()));
        EXPECT_THAT(adornment.chrome.hoverPaths, SizeIs(1));
      }
    }
    EXPECT_THAT(sawOuter, IsTrue());
    EXPECT_THAT(sawInner, IsTrue());
  }
}

}  // namespace donner::editor
