#include "donner/editor/SelectTool.h"

#include <gmock/gmock.h>

#include <atomic>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "donner/base/EcsRegistry.h"
#include "donner/base/tests/BaseTestUtils.h"
#include "donner/editor/EditorApp.h"
#include "donner/editor/SelectionAabb.h"
#include "donner/svg/SVGGeometryElement.h"
#include "donner/svg/SVGGraphicsElement.h"
#include "gtest/gtest.h"

namespace donner::editor {
namespace {

constexpr std::string_view kTwoRectsSvg =
    R"(<svg xmlns="http://www.w3.org/2000/svg" width="200" height="200">
         <rect id="r1" x="10" y="10" width="20" height="20" fill="red"/>
         <rect id="r2" x="100" y="100" width="40" height="40" fill="blue"/>
       </svg>)";

constexpr std::string_view kCompositeSiblingSvg =
    R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="200" height="200">
         <defs>
           <filter id="halo">
             <feGaussianBlur stdDeviation="1"/>
           </filter>
         </defs>
         <g id="layer">
           <g id="anchor" filter="url(#halo)">
             <rect id="anchor_leaf" x="10" y="10" width="20" height="20" fill="black"/>
           </g>
         </g>
         <g id="peer_contained">
           <rect id="peer_contained_leaf" x="20" y="10" width="12" height="20" fill="cyan"/>
         </g>
         <g id="peer_excluded">
           <rect id="peer_excluded_leaf" x="20" y="40" width="20" height="20" fill="white"/>
         </g>
       </svg>)svg";

constexpr std::string_view kPlainGroupSiblingSvg =
    R"(<svg xmlns="http://www.w3.org/2000/svg" width="200" height="200">
         <g id="plain_group">
           <rect id="plain_leaf" x="10" y="10" width="20" height="20" fill="black"/>
         </g>
         <g id="plain_peer">
           <rect id="plain_peer_leaf" x="20" y="10" width="12" height="20" fill="cyan"/>
         </g>
       </svg>)";

constexpr std::string_view kOverlappingRectsSvg =
    R"(<svg xmlns="http://www.w3.org/2000/svg" width="120" height="120">
         <rect id="back" x="10" y="10" width="90" height="90" fill="red"/>
         <rect id="front" x="40" y="40" width="50" height="50" fill="blue"/>
       </svg>)";

constexpr std::string_view kResizeRectSvg =
    R"(<svg xmlns="http://www.w3.org/2000/svg" width="120" height="120">
         <rect id="target" x="20" y="20" width="40" height="20" fill="red"/>
       </svg>)";

constexpr std::string_view kTransformedAncestorSvg =
    R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="300" height="300">
      <g transform="rotate(10) translate(100, 10)">
        <rect id="target" x="10" y="10" width="80" height="40" fill="red"/>
      </g>
    </svg>)svg";

constexpr std::string_view kSmallScaleAncestorSvg =
    R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
      <g transform="scale(0.00001)">
        <rect id="target" x="1000000" y="1000000" width="2000000" height="1000000"
              fill="red"/>
      </g>
    </svg>)svg";

constexpr std::string_view kSingularExtraAncestorSvg =
    R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="120" height="120">
      <rect id="primary" x="10" y="10" width="20" height="20" fill="red"/>
      <g transform="scale(0)">
        <rect id="singular" x="1000000" y="1000000" width="20" height="20" fill="blue"/>
      </g>
    </svg>)svg";

constexpr std::string_view kDifferentlyTransformedParentsSvg =
    R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="500" height="300">
      <g transform="rotate(10) translate(40, 20)">
        <rect id="first" x="10" y="10" width="40" height="30" fill="red"/>
      </g>
      <g transform="scale(1.5, 0.75) translate(180, 50)">
        <rect id="second" x="10" y="10" width="40" height="30" fill="blue"/>
      </g>
    </svg>)svg";

constexpr std::string_view kRotateRingNeighborSvg =
    R"(<svg xmlns="http://www.w3.org/2000/svg" width="120" height="120">
         <rect id="target" x="10" y="10" width="20" height="20" fill="red"/>
         <rect id="nearby" x="40" y="16" width="12" height="12" fill="blue"/>
       </svg>)";

Vector2d TranslationOf(const Transform2d& transform) {
  return Vector2d(transform.data[4], transform.data[5]);
}

Vector2d TranslationDelta(const Transform2d& start, const Transform2d& end) {
  return Vector2d(end.data[4] - start.data[4], end.data[5] - start.data[5]);
}

auto Vector2NearExact(double x, double y) {
  return Vector2Eq(testing::DoubleNear(x, 1e-6), testing::DoubleNear(y, 1e-6));
}

class SelectToolTest : public ::testing::Test {
protected:
  void SetUp() override { ASSERT_TRUE(app.loadFromString(kTwoRectsSvg)); }

  void loadSvg(std::string_view svg) { ASSERT_TRUE(app.loadFromString(svg)); }

  svg::SVGElement elementById(std::string_view id) {
    auto element = app.document().document().querySelector(id);
    EXPECT_TRUE(element.has_value()) << "no element matching " << id;
    return *element;
  }

  Transform2d transformOf(std::string_view id) {
    auto element = app.document().document().querySelector(id);
    EXPECT_TRUE(element.has_value());
    return element->cast<svg::SVGGraphicsElement>().transform();
  }

  Transform2d documentFromElementOf(std::string_view id) {
    return elementById(id).cast<svg::SVGGraphicsElement>().elementFromWorld();
  }

  std::vector<std::string> selectedElementIds() {
    std::vector<std::string> ids;
    for (const svg::SVGElement& element : app.selectedElements()) {
      ids.emplace_back(element.id());
    }
    return ids;
  }

  Box2d worldBoundsOf(std::string_view id) {
    auto element = app.document().document().querySelector(id);
    EXPECT_TRUE(element.has_value());
    auto bounds = element->cast<svg::SVGGeometryElement>().worldBounds();
    EXPECT_TRUE(bounds.has_value());
    return *bounds;
  }

  bool selectionIs(std::string_view id) {
    const auto& selection = app.selectedElement();
    if (!selection.has_value()) {
      return false;
    }
    return *selection == elementById(id);
  }

  bool selectionContainsId(std::string_view id) const {
    for (const svg::SVGElement& selected : app.selectedElements()) {
      if (selected.id() == id) {
        return true;
      }
    }
    return false;
  }

  void quickClick(const Vector2d& point) {
    tool.onMouseDown(app, point, MouseModifiers{});
    tool.onMouseUp(app, point);
  }

  void drag(const Vector2d& start, const Vector2d& end) {
    tool.onMouseDown(app, start, MouseModifiers{});
    tool.onMouseMove(app, end, /*buttonHeld=*/true);
    tool.onMouseUp(app, end);
  }

  EditorApp app;
  SelectTool tool;
};

TEST_F(SelectToolTest, ClickInsideElementSelectsIt) {
  tool.onMouseDown(app, Vector2d(15.0, 15.0), MouseModifiers{});
  tool.onMouseUp(app, Vector2d(15.0, 15.0));

  EXPECT_TRUE(app.hasSelection());
  EXPECT_TRUE(selectionIs("#r1"));
  EXPECT_FALSE(tool.isDragging());
}

TEST_F(SelectToolTest, LockedElementCannotBeSelectedAndFlashesRejection) {
  loadSvg(R"(<svg xmlns="http://www.w3.org/2000/svg" width="120" height="120">
    <rect id="locked" data-donner-locked="true" x="10" y="10" width="40" height="40" fill="red"/>
  </svg>)");

  EXPECT_FALSE(tool.lockedRejectionFlash().has_value());
  quickClick(Vector2d(20.0, 20.0));

  EXPECT_FALSE(app.hasSelection()) << "a locked element must not be selectable";
  ASSERT_TRUE(tool.lockedRejectionFlash().has_value()) << "rejected click should flash red";
  EXPECT_EQ(tool.lockedRejectionFlash()->element.id(), "locked");
  EXPECT_GT(tool.lockedRejectionFlash()->intensity, 0.0f);

  // The flash fades out and clears after its duration.
  tool.tickLockedRejectionFlash(1.0f);
  EXPECT_FALSE(tool.lockedRejectionFlash().has_value());
}

TEST_F(SelectToolTest, ElementInLockedGroupCannotBeSelected) {
  loadSvg(R"(<svg xmlns="http://www.w3.org/2000/svg" width="120" height="120">
    <g id="grp" data-donner-locked="true">
      <rect id="child" x="10" y="10" width="40" height="40" fill="red"/>
    </g>
  </svg>)");

  quickClick(Vector2d(20.0, 20.0));
  EXPECT_FALSE(app.hasSelection()) << "a child of a locked group must not be selectable";
  ASSERT_TRUE(tool.lockedRejectionFlash().has_value());
  // The flash targets the entire locked layer (the `<g>` that carries the lock
  // marker), not the clicked leaf - so the overlay outline and the Layers-panel
  // row both highlight the whole group.
  EXPECT_EQ(tool.lockedRejectionFlash()->element.id(), "grp")
      << "clicking a leaf inside a locked group must flash the locked group, not the leaf";
}

TEST_F(SelectToolTest, PlainClickOnLockedElementClearsExistingSelection) {
  loadSvg(R"(<svg xmlns="http://www.w3.org/2000/svg" width="160" height="120">
    <rect id="free" x="80" y="10" width="40" height="40" fill="blue"/>
    <g id="locked_group" data-donner-locked="true">
      <rect id="locked_child" x="10" y="10" width="40" height="40" fill="red"/>
    </g>
  </svg>)");

  app.setSelection(elementById("#free"));
  ASSERT_TRUE(app.hasSelection());

  quickClick(Vector2d(20.0, 20.0));

  EXPECT_FALSE(app.hasSelection())
      << "a locked rejected click should still act like a non-select deselect";
  ASSERT_TRUE(tool.lockedRejectionFlash().has_value());
  EXPECT_EQ(tool.lockedRejectionFlash()->element.id(), "locked_group");
}

TEST_F(SelectToolTest, ShiftClickInLockedGroupFlashesLockedAncestor) {
  loadSvg(R"(<svg xmlns="http://www.w3.org/2000/svg" width="120" height="120">
    <g id="grp" data-donner-locked="true">
      <g id="inner">
        <rect id="child" x="10" y="10" width="40" height="40" fill="red"/>
      </g>
    </g>
  </svg>)");

  MouseModifiers shift;
  shift.shift = true;
  tool.onMouseDown(app, Vector2d(20.0, 20.0), shift);
  tool.onMouseUp(app, Vector2d(20.0, 20.0));

  EXPECT_FALSE(app.hasSelection()) << "shift+click on a locked descendant must be rejected";
  ASSERT_TRUE(tool.lockedRejectionFlash().has_value());
  // Resolve past the un-marked intermediate `<g id="inner">` to the marked
  // `<g id="grp">`.
  EXPECT_EQ(tool.lockedRejectionFlash()->element.id(), "grp")
      << "flash must walk to the nearest locked ancestor, skipping unmarked groups";
}

TEST_F(SelectToolTest, ClickInEmptySpaceClearsSelection) {
  app.setSelection(elementById("#r1"));
  EXPECT_TRUE(app.hasSelection());

  tool.onMouseDown(app, Vector2d(180.0, 180.0), MouseModifiers{});
  EXPECT_FALSE(app.hasSelection());
  EXPECT_FALSE(tool.isDragging());
}

TEST_F(SelectToolTest, ClickOnDifferentElementSwitchesSelection) {
  tool.onMouseDown(app, Vector2d(15.0, 15.0), MouseModifiers{});
  tool.onMouseUp(app, Vector2d(15.0, 15.0));
  ASSERT_TRUE(selectionIs("#r1"));

  tool.onMouseDown(app, Vector2d(110.0, 110.0), MouseModifiers{});
  tool.onMouseUp(app, Vector2d(110.0, 110.0));

  EXPECT_TRUE(selectionIs("#r2"));
}

// Pins the elevation contract: clicking inside a `<g filter>` selects
// the filter group itself, NOT the clicked leaf path. Sibling layers are
// NOT swept into the selection - auto-expansion to composite peers was
// explicitly vetoed (issue #582 follow-up): if a document author wants
// siblings to move together they wrap them in a `<g>`; the editor
// respects the DOM and doesn't guess.
TEST_F(SelectToolTest, ClickInsideFilterGroupSelectsTheGroupNotSiblings) {
  loadSvg(kCompositeSiblingSvg);

  quickClick(Vector2d(12.0, 20.0));

  ASSERT_EQ(app.selectedElements().size(), 1u);
  EXPECT_THAT(selectedElementIds(), testing::ElementsAre("anchor"))
      << "elevation lands on the filter-g, single-element selection";

  drag(Vector2d(12.0, 20.0), Vector2d(42.0, 50.0));
  ASSERT_TRUE(app.flushFrame());

  EXPECT_DOUBLE_EQ(transformOf("#anchor").data[4], 30.0);
  EXPECT_DOUBLE_EQ(transformOf("#anchor").data[5], 30.0);
  EXPECT_DOUBLE_EQ(transformOf("#peer_contained").data[4], 0.0)
      << "contained sibling stays put - no auto-expansion";
  EXPECT_DOUBLE_EQ(transformOf("#peer_contained").data[5], 0.0);
  EXPECT_DOUBLE_EQ(transformOf("#peer_excluded").data[4], 0.0);
  EXPECT_DOUBLE_EQ(transformOf("#peer_excluded").data[5], 0.0);
}

TEST_F(SelectToolTest, TopLevelLayersAllowSelectionOfTheirDirectShapes) {
  loadSvg(kPlainGroupSiblingSvg);

  quickClick(Vector2d(12.0, 20.0));

  ASSERT_EQ(app.selectedElements().size(), 1u);
  EXPECT_THAT(selectedElementIds(), testing::ElementsAre("plain_leaf"))
      << "A top-level layer does not become the selected object";

  drag(Vector2d(12.0, 20.0), Vector2d(32.0, 40.0));
  ASSERT_TRUE(app.flushFrame());

  EXPECT_DOUBLE_EQ(transformOf("#plain_leaf").data[4], 20.0);
  EXPECT_DOUBLE_EQ(transformOf("#plain_leaf").data[5], 20.0);
  EXPECT_DOUBLE_EQ(transformOf("#plain_peer").data[4], 0.0);
  EXPECT_DOUBLE_EQ(transformOf("#plain_peer").data[5], 0.0);
}

TEST_F(SelectToolTest, SelectAndDirectSelectTreatLayerGroupsDifferently) {
  loadSvg(R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="120" height="120">
    <g id="layer"><g id="group"><rect id="shape" x="10" y="10" width="40" height="40"/></g></g>
  </svg>)svg");
  quickClick(Vector2d(25, 25));
  EXPECT_THAT(selectedElementIds(), testing::ElementsAre("group"));

  app.clearSelection();
  tool.setDirectSelection(true);
  quickClick(Vector2d(25, 25));
  EXPECT_THAT(selectedElementIds(), testing::ElementsAre("shape"));
}

TEST_F(SelectToolTest, XrayStackRespectsShapeGeometryLocksAndInstanceIsolation) {
  loadSvg(R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="160" height="100">
    <defs><g id="tile"><rect id="back" width="40" height="40"/>
      <circle id="front" cx="20" cy="20" r="15"/></g></defs>
    <rect id="paper" width="160" height="100"/>
    <g id="layer"><g><use id="stamp" x="50" y="10" href="#tile"/></g></g>
    <rect width="160" height="100" data-donner-locked="true"/>
  </svg>)svg");
  const auto hits = [&](double x, double y) {
    std::vector<std::string> ids;
    for (const auto& hit : app.xrayHits(Vector2d(x, y))) {
      ids.push_back(hit.withReadAccess(
          [&](svg::DocumentReadAccess&, EntityHandle) { return std::string(hit.id()); }));
    }
    return ids;
  };
  EXPECT_THAT(hits(70, 30), testing::ElementsAre("stamp", "paper"));
  ASSERT_TRUE(app.enterGroupEdit(elementById("#layer")));
  EXPECT_THAT(hits(70, 30), testing::ElementsAre("stamp"));
  ASSERT_TRUE(app.enterUseEdit(elementById("#stamp")));
  EXPECT_THAT(hits(70, 30), testing::ElementsAre("front", "back"));
  EXPECT_THAT(hits(51, 11), testing::ElementsAre("back"));
  EXPECT_THAT(hits(10, 10), testing::IsEmpty());
}

TEST_F(SelectToolTest, DoubleClickUseEditsItsSharedDefinitionInPlace) {
  loadSvg(R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="200" height="120">
    <defs><g id="tile"><rect id="shape" width="30" height="30"/></g></defs>
    <use id="first" x="10" y="20" href="#tile"/>
    <use id="second" x="110" y="20" href="#tile"/>
  </svg>)svg");

  tool.setDirectSelection(true);
  quickClick(Vector2d(25, 35));
  EXPECT_THAT(selectedElementIds(), testing::ElementsAre("first"));

  tool.onMouseDown(app, Vector2d(25, 35), MouseModifiers{.doubleClick = true});
  tool.onMouseUp(app, Vector2d(25, 35));
  EXPECT_THAT(app.focusedUse(), testing::Optional(elementById("#first")));
  EXPECT_THAT(app.editingScope(), testing::Optional(elementById("#tile")));
  EXPECT_THAT(app.editingFocusBounds(), testing::SizeIs(2));
  EXPECT_THAT(app.hitTest(Vector2d(125, 35)), testing::Eq(std::nullopt));

  drag(Vector2d(25, 35), Vector2d(31, 43));
  ASSERT_TRUE(app.flushFrame());
  EXPECT_THAT(selectedElementIds(), testing::ElementsAre("shape"));
  EXPECT_EQ(transformOf("#shape"), Transform2d::Translate(6, 8));
  EXPECT_EQ(transformOf("#first"), Transform2d());
  EXPECT_EQ(transformOf("#second"), Transform2d());
  ASSERT_TRUE(app.exitGroupEdit());
  EXPECT_THAT(selectedElementIds(), testing::ElementsAre("first"));
}

TEST_F(SelectToolTest, NestedUseFocusBoundsExcludeDistantSiblingForEveryCopy) {
  loadSvg(R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="300" height="180">
    <defs><g id="tile">
      <g id="nested" transform="rotate(45)">
        <rect width="20" height="20" fill="blue" stroke="inherit"/>
      </g>
      <rect id="distant" x="80" y="60" width="15" height="15"/>
    </g></defs>
    <use id="first" href="#tile" transform="translate(50 50) rotate(-45)"
         stroke="black" stroke-width="6"/>
    <use id="second" href="#tile" transform="translate(200 50) rotate(-45)"
         stroke="black" stroke-width="10"/>
  </svg>)svg");
  ASSERT_TRUE(app.enterUseEdit(elementById("#first")));
  ASSERT_TRUE(app.enterGroupEdit(elementById("#nested")));

  const auto bounds = app.editingFocusBounds();
  ASSERT_THAT(bounds, testing::SizeIs(2));
  EXPECT_NEAR(bounds[0].width(), 26.0, 1e-6);
  EXPECT_NEAR(bounds[0].height(), 26.0, 1e-6);
  EXPECT_NEAR(bounds[1].width(), 30.0, 1e-6);
  EXPECT_NEAR(bounds[1].height(), 30.0, 1e-6);
  const auto stationary = SnapshotStationaryScopeBoundsForUse(
      *app.editingScope(), {}, app.focusedUse()->cast<svg::SVGGraphicsElement>());
  ASSERT_THAT(stationary, testing::SizeIs(2));
  ASSERT_THAT(stationary[0], testing::Ne(std::nullopt));
  ASSERT_THAT(stationary[1], testing::Ne(std::nullopt));
  EXPECT_NEAR(stationary[0]->width(), 26.0, 1e-6);
  EXPECT_NEAR(stationary[1]->width(), 30.0, 1e-6);
}

TEST_F(SelectToolTest, MissingActiveFocusBoundsDoNotPromoteVisibleCopy) {
  loadSvg(R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="260" height="100">
    <defs><g id="tile"><text x="0" y="30">Hi</text></g></defs>
    <use id="first" x="20" href="#tile" font-size="0"/>
    <use id="second" x="160" href="#tile" font-size="24"/>
  </svg>)svg");
  ASSERT_TRUE(app.enterUseEdit(elementById("#first")));

  EXPECT_THAT(app.editingFocusBounds(), testing::IsEmpty());
}

TEST_F(SelectToolTest, UseIsolationCanDragAReferencedLeafWithoutMovingItsParent) {
  loadSvg(R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="200" height="120">
    <defs><g id="container"><rect id="leaf" width="30" height="30"/></g></defs>
    <use id="instance" x="20" y="20" href="#leaf"/>
  </svg>)svg");

  tool.onMouseDown(app, Vector2d(35, 35), MouseModifiers{.doubleClick = true});
  tool.onMouseUp(app, Vector2d(35, 35));
  ASSERT_THAT(app.editingScope(), testing::Optional(elementById("#leaf")));
  drag(Vector2d(35, 35), Vector2d(45, 39));
  ASSERT_TRUE(app.flushFrame());

  EXPECT_THAT(selectedElementIds(), testing::ElementsAre("leaf"));
  EXPECT_EQ(transformOf("#leaf"), Transform2d::Translate(10, 4));
  EXPECT_EQ(transformOf("#container"), Transform2d());
}

TEST_F(SelectToolTest, DragTranslatesSelectedElement) {
  quickClick(Vector2d(15.0, 15.0));
  ASSERT_TRUE(selectionIs("#r1"));

  drag(Vector2d(15.0, 15.0), Vector2d(40.0, 35.0));

  ASSERT_TRUE(app.flushFrame());

  // Drag delta is (25, 20) → element's local transform should now reflect
  // a parent-space translation by that amount.
  const Transform2d after = transformOf("#r1");
  EXPECT_DOUBLE_EQ(after.data[4], 25.0);
  EXPECT_DOUBLE_EQ(after.data[5], 20.0);
}

TEST_F(SelectToolTest, DragPreviewTracksLatestDeltaBeforeMouseUp) {
  app.setSelection(elementById("#r1"));
  EXPECT_FALSE(tool.dragHasVisualChange());
  tool.onMouseDown(app, Vector2d(15.0, 15.0), MouseModifiers{});
  EXPECT_FALSE(tool.dragHasVisualChange());
  tool.onMouseMove(app, Vector2d(50.0, 35.0), /*buttonHeld=*/true);

  ASSERT_TRUE(tool.activeDragPreview().has_value());
  EXPECT_TRUE(tool.dragHasVisualChange());
  EXPECT_DOUBLE_EQ(tool.activeDragPreview()->translation.x, 35.0);
  EXPECT_DOUBLE_EQ(tool.activeDragPreview()->translation.y, 20.0);
  EXPECT_EQ(tool.activeDragPreview()->pointerDocumentPoint, Vector2d(50.0, 35.0));
  EXPECT_TRUE(tool.activeDragPreview()->mouseDown);
  // DOM is source of truth during drag - `onMouseMove` queues a
  // `SetTransformCommand` on every move even on the composited path.
  // The compositor's fast path detects the pure-translation delta and
  // reuses the cached drag-layer bitmap via its internal composition
  // transform, but the DOM is kept in sync so the canvas view and the
  // backing document never disagree.
  EXPECT_EQ(app.document().queue().size(), 1u);
}

TEST_F(SelectToolTest, RepeatedResolvedPoseDoesNotInvalidateCommittedDocument) {
  app.setSelection(elementById("#r1"));
  tool.onMouseDown(app, Vector2d(15, 15), MouseModifiers{});
  tool.onMouseMove(app, Vector2d(50, 35), true);
  ASSERT_TRUE(app.flushFrame());
  const auto version = app.document().currentFrameVersion();
  const auto revision = app.document().document().handle()->revision();
  tool.onMouseMove(app, Vector2d(50, 35), true);
  EXPECT_FALSE(app.document().hasPendingMutations());
  EXPECT_FALSE(app.flushFrame());
  EXPECT_EQ(app.document().currentFrameVersion(), version);
  EXPECT_EQ(app.document().document().handle()->revision(), revision);
  ASSERT_TRUE(tool.activeDragPreview().has_value());
  EXPECT_EQ(tool.activeDragPreview()->translation, Vector2d(35, 20));
  tool.onMouseMove(app, Vector2d(60, 45), true);
  EXPECT_TRUE(app.document().hasPendingMutations());
  EXPECT_TRUE(app.flushFrame());
  EXPECT_EQ(transformOf("#r1"), Transform2d::Translate(Vector2d(45, 30)));
}

TEST_F(SelectToolTest, MultipleMoveEventsCoalesceToFinalDelta) {
  app.setSelection(elementById("#r1"));
  tool.onMouseDown(app, Vector2d(15.0, 15.0), MouseModifiers{});
  tool.onMouseMove(app, Vector2d(20.0, 15.0), /*buttonHeld=*/true);
  tool.onMouseMove(app, Vector2d(30.0, 20.0), /*buttonHeld=*/true);
  tool.onMouseMove(app, Vector2d(50.0, 35.0), /*buttonHeld=*/true);
  tool.onMouseUp(app, Vector2d(50.0, 35.0));

  // Three SetTransform commands queued, all for the same entity.
  EXPECT_EQ(app.document().queue().size(), 3u);
  ASSERT_TRUE(app.flushFrame());

  // After flush, the final transform reflects only the last move's delta:
  // start=(15,15), end=(50,35) → delta=(35,20).
  const Transform2d after = transformOf("#r1");
  EXPECT_DOUBLE_EQ(after.data[4], 35.0);
  EXPECT_DOUBLE_EQ(after.data[5], 20.0);
}

TEST_F(SelectToolTest, MoveWithoutButtonHeldIsHover) {
  tool.onMouseDown(app, Vector2d(15.0, 15.0), MouseModifiers{});
  tool.onMouseUp(app, Vector2d(15.0, 15.0));

  // Hover after the drag - should NOT translate the element.
  tool.onMouseMove(app, Vector2d(50.0, 50.0), /*buttonHeld=*/false);

  EXPECT_EQ(app.document().queue().size(), 0u);
  EXPECT_FALSE(tool.isDragging());
}

TEST_F(SelectToolTest, MoveWithoutDownIsIgnored) {
  // Mouse move with button held but no preceding mouse-down - could happen
  // if the user starts dragging from outside the viewport. Should not
  // crash and should not produce any commands.
  tool.onMouseMove(app, Vector2d(50.0, 50.0), /*buttonHeld=*/true);

  EXPECT_EQ(app.document().queue().size(), 0u);
  EXPECT_FALSE(tool.isDragging());
}

TEST_F(SelectToolTest, MissedClickEndsAnyPriorDragSilently) {
  // Drag in progress on r1...
  app.setSelection(elementById("#r1"));
  tool.onMouseDown(app, Vector2d(15.0, 15.0), MouseModifiers{});
  EXPECT_TRUE(tool.isDragging());

  // ...interrupted by a click in empty space (e.g. tool refocus).
  tool.onMouseDown(app, Vector2d(180.0, 180.0), MouseModifiers{});
  EXPECT_FALSE(tool.isDragging());
  EXPECT_FALSE(app.hasSelection());
}

TEST_F(SelectToolTest, DragWithMoveRecordsUndoEntry) {
  app.setSelection(elementById("#r1"));
  drag(Vector2d(15.0, 15.0), Vector2d(40.0, 35.0));

  EXPECT_EQ(app.undoTimeline().entryCount(), 1u);
  EXPECT_TRUE(app.canUndo());
  ASSERT_TRUE(app.undoTimeline().nextUndoLabel().has_value());
  EXPECT_EQ(*app.undoTimeline().nextUndoLabel(), "Move element");
}

TEST_F(SelectToolTest, ClickWithoutDragDoesNotRecordUndo) {
  tool.onMouseDown(app, Vector2d(15.0, 15.0), MouseModifiers{});
  tool.onMouseUp(app, Vector2d(15.0, 15.0));

  EXPECT_EQ(app.undoTimeline().entryCount(), 0u);
  EXPECT_FALSE(app.canUndo());
}

TEST_F(SelectToolTest, UndoRestoresElementToPreDragPosition) {
  // Drag r1 by (25, 20) and flush.
  app.setSelection(elementById("#r1"));
  drag(Vector2d(15.0, 15.0), Vector2d(40.0, 35.0));
  ASSERT_TRUE(app.flushFrame());

  // Undo through EditorApp (which routes through the command queue).
  app.undo();
  ASSERT_TRUE(app.flushFrame());

  // r1's transform should be back to identity.
  const Transform2d after = transformOf("#r1");
  EXPECT_DOUBLE_EQ(after.data[4], 0.0);
  EXPECT_DOUBLE_EQ(after.data[5], 0.0);
}

TEST_F(SelectToolTest, UndoOfUndoReappliesTheDrag) {
  app.setSelection(elementById("#r1"));
  drag(Vector2d(15.0, 15.0), Vector2d(40.0, 35.0));
  ASSERT_TRUE(app.flushFrame());

  // Undo the drag.
  app.undo();
  ASSERT_TRUE(app.flushFrame());
  EXPECT_DOUBLE_EQ(transformOf("#r1").data[4], 0.0);

  // Break the chain and undo again - should re-apply the drag delta.
  app.undoTimeline().breakUndoChain();
  app.undo();
  ASSERT_TRUE(app.flushFrame());

  const Transform2d after = transformOf("#r1");
  EXPECT_DOUBLE_EQ(after.data[4], 25.0);
  EXPECT_DOUBLE_EQ(after.data[5], 20.0);
}

TEST_F(SelectToolTest, MultiStepDragCollapsesToSingleUndoEntry) {
  app.setSelection(elementById("#r1"));
  tool.onMouseDown(app, Vector2d(15.0, 15.0), MouseModifiers{});
  tool.onMouseMove(app, Vector2d(20.0, 15.0), /*buttonHeld=*/true);
  tool.onMouseMove(app, Vector2d(30.0, 20.0), /*buttonHeld=*/true);
  tool.onMouseMove(app, Vector2d(50.0, 35.0), /*buttonHeld=*/true);
  tool.onMouseUp(app, Vector2d(50.0, 35.0));

  // 60fps drag → many SetTransform commands, but exactly one undo entry.
  EXPECT_EQ(app.undoTimeline().entryCount(), 1u);
}

TEST_F(SelectToolTest, RedoAfterUndoRestoresPostDragState) {
  app.setSelection(elementById("#r1"));
  drag(Vector2d(15.0, 15.0), Vector2d(40.0, 35.0));
  ASSERT_TRUE(app.flushFrame());

  app.undo();
  ASSERT_TRUE(app.flushFrame());
  EXPECT_DOUBLE_EQ(transformOf("#r1").data[4], 0.0);
  EXPECT_DOUBLE_EQ(transformOf("#r1").data[5], 0.0);
  EXPECT_TRUE(app.canRedo());

  app.redo();
  ASSERT_TRUE(app.flushFrame());
  EXPECT_DOUBLE_EQ(transformOf("#r1").data[4], 25.0);
  EXPECT_DOUBLE_EQ(transformOf("#r1").data[5], 20.0);
  EXPECT_FALSE(app.canRedo());
}

TEST_F(SelectToolTest, UndoRedoCyclesStayConsistent) {
  // Drag by (25, 20).
  app.setSelection(elementById("#r1"));
  drag(Vector2d(15.0, 15.0), Vector2d(40.0, 35.0));
  ASSERT_TRUE(app.flushFrame());

  // Three undo/redo cycles - each pair should leave the element at its
  // post-drag position.
  for (int i = 0; i < 3; ++i) {
    app.undo();
    ASSERT_TRUE(app.flushFrame());
    EXPECT_DOUBLE_EQ(transformOf("#r1").data[4], 0.0) << "iteration " << i;

    app.redo();
    ASSERT_TRUE(app.flushFrame());
    EXPECT_DOUBLE_EQ(transformOf("#r1").data[4], 25.0) << "iteration " << i;
  }
}

TEST_F(SelectToolTest, RedoWithNothingToRedoIsNoOp) {
  // Nothing in the timeline → redo is a no-op.
  app.redo();
  EXPECT_FALSE(app.flushFrame());
}

TEST_F(SelectToolTest, RedoWithoutPriorUndoDoesNotUndoCompletedDrag) {
  app.setSelection(elementById("#r1"));
  drag(Vector2d(15.0, 15.0), Vector2d(40.0, 35.0));
  ASSERT_TRUE(app.flushFrame());
  ASSERT_FALSE(app.canRedo());

  app.redo();
  EXPECT_FALSE(app.flushFrame());
  EXPECT_DOUBLE_EQ(transformOf("#r1").data[4], 25.0);
  EXPECT_DOUBLE_EQ(transformOf("#r1").data[5], 20.0);
}

TEST_F(SelectToolTest, TwoDifferentDragsBothUndoableInOrder) {
  // Drag r1 by (25, 20).
  app.setSelection(elementById("#r1"));
  drag(Vector2d(15.0, 15.0), Vector2d(40.0, 35.0));
  ASSERT_TRUE(app.flushFrame());

  // Drag r2 by (10, 5).
  app.setSelection(elementById("#r2"));
  drag(Vector2d(120.0, 120.0), Vector2d(130.0, 125.0));
  ASSERT_TRUE(app.flushFrame());

  EXPECT_EQ(app.undoTimeline().entryCount(), 2u);

  // Undo: r2 back to identity, r1 still moved.
  app.undo();
  ASSERT_TRUE(app.flushFrame());
  EXPECT_DOUBLE_EQ(transformOf("#r2").data[4], 0.0);
  EXPECT_DOUBLE_EQ(transformOf("#r1").data[4], 25.0);

  // Undo again: r1 back to identity too.
  app.undo();
  ASSERT_TRUE(app.flushFrame());
  EXPECT_DOUBLE_EQ(transformOf("#r1").data[4], 0.0);
  EXPECT_DOUBLE_EQ(transformOf("#r2").data[4], 0.0);
}

// ---------------------------------------------------------------------------
// Multi-select (shift+click) and marquee selection.
// ---------------------------------------------------------------------------

TEST_F(SelectToolTest, ShiftClickAddsElementsToSelection) {
  // Plain click on r1 → selection = {r1}.
  tool.onMouseDown(app, Vector2d(15.0, 15.0), MouseModifiers{});
  tool.onMouseUp(app, Vector2d(15.0, 15.0));
  ASSERT_EQ(app.selectedElements().size(), 1u);
  EXPECT_THAT(selectedElementIds(), testing::ElementsAre("r1"));

  // Shift+click on r2 → selection = {r1, r2}.
  MouseModifiers shift;
  shift.shift = true;
  tool.onMouseDown(app, Vector2d(120.0, 120.0), shift);
  tool.onMouseUp(app, Vector2d(120.0, 120.0));
  ASSERT_EQ(app.selectedElements().size(), 2u);
}

TEST_F(SelectToolTest, ShiftClickOnSelectedElementTogglesItOff) {
  tool.onMouseDown(app, Vector2d(15.0, 15.0), MouseModifiers{});
  tool.onMouseUp(app, Vector2d(15.0, 15.0));
  ASSERT_EQ(app.selectedElements().size(), 1u);

  MouseModifiers shift;
  shift.shift = true;
  tool.onMouseDown(app, Vector2d(15.0, 15.0), shift);
  tool.onMouseUp(app, Vector2d(15.0, 15.0));
  EXPECT_TRUE(app.selectedElements().empty());
}

TEST_F(SelectToolTest, ShiftClickDoesNotStartDrag) {
  // Pre-condition: r1 is selected.
  tool.onMouseDown(app, Vector2d(15.0, 15.0), MouseModifiers{});
  tool.onMouseUp(app, Vector2d(15.0, 15.0));

  // Shift+click on r2: should toggle r2 in, but NOT start a drag -
  // even if the cursor moves before the next mouseup, the element
  // shouldn't translate.
  MouseModifiers shift;
  shift.shift = true;
  tool.onMouseDown(app, Vector2d(120.0, 120.0), shift);
  EXPECT_FALSE(tool.isDragging());

  tool.onMouseMove(app, Vector2d(150.0, 150.0), /*buttonHeld=*/true);
  ASSERT_TRUE(app.flushFrame() || true);  // No-op flush is fine.
  EXPECT_DOUBLE_EQ(transformOf("#r2").data[4], 0.0);
  EXPECT_DOUBLE_EQ(transformOf("#r2").data[5], 0.0);
}

TEST_F(SelectToolTest, ShiftClickInRotateRingAddsNearbyElementInsteadOfRotating) {
  loadSvg(kRotateRingNeighborSvg);
  app.setSelection(elementById("#target"));

  MouseModifiers shift;
  shift.shift = true;
  tool.onMouseDown(app, Vector2d(44.0, 20.0), shift);
  tool.onMouseMove(app, Vector2d(20.0, 44.0), /*buttonHeld=*/true, shift);
  tool.onMouseUp(app, Vector2d(20.0, 44.0));

  EXPECT_FALSE(tool.activeGesturePreview().has_value());
  ASSERT_EQ(app.selectedElements().size(), 2u);
  EXPECT_TRUE(selectionContainsId("target"));
  EXPECT_TRUE(selectionContainsId("nearby"));
  EXPECT_DOUBLE_EQ(transformOf("#target").data[0], 1.0);
  EXPECT_DOUBLE_EQ(transformOf("#target").data[1], 0.0);
  EXPECT_DOUBLE_EQ(transformOf("#nearby").data[0], 1.0);
  EXPECT_DOUBLE_EQ(transformOf("#nearby").data[1], 0.0);
}

TEST_F(SelectToolTest, ClickOnEmptySpaceStartsMarquee) {
  // r1 lives at (10..30, 10..30); (60, 60) is a clean miss.
  tool.onMouseDown(app, Vector2d(60.0, 60.0), MouseModifiers{});
  EXPECT_TRUE(tool.isMarqueeing());
  EXPECT_FALSE(tool.isDragging());
  // Plain click on empty space clears the selection up-front.
  EXPECT_FALSE(app.hasSelection());

  ASSERT_TRUE(tool.marqueeRect().has_value());
  // Initial marquee is a degenerate point.
  const Box2d initialRect = *tool.marqueeRect();
  EXPECT_DOUBLE_EQ(initialRect.width(), 0.0);
  EXPECT_DOUBLE_EQ(initialRect.height(), 0.0);
}

TEST_F(SelectToolTest, BeginMarqueeStartsDragSelectWithoutSelectingInitialHit) {
  loadSvg(R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="200" height="200">
                  <rect id="background" x="0" y="0" width="200" height="200" fill="white"/>
                  <rect id="target" x="70" y="70" width="20" height="20" fill="red"/>
                </svg>)svg");

  tool.beginMarquee(app, Vector2d(75.0, 75.0), /*additive=*/false);
  EXPECT_FALSE(app.hasSelection())
      << "Hold-to-marquee starts from the shell without selecting the element under the press.";
  EXPECT_FALSE(tool.isDragging());
  EXPECT_TRUE(tool.isMarqueeing());

  tool.onMouseMove(app, Vector2d(100.0, 100.0), /*buttonHeld=*/true);

  EXPECT_TRUE(tool.isMarqueeing());
  EXPECT_FALSE(tool.isDragging());
  ASSERT_TRUE(tool.marqueeRect().has_value());
  EXPECT_EQ(tool.marqueeRect()->topLeft, Vector2d(75.0, 75.0));
  EXPECT_EQ(tool.marqueeRect()->bottomRight, Vector2d(100.0, 100.0));
}

TEST_F(SelectToolTest, ClickHitsCurrentSelectionIncludesSelectedDescendants) {
  loadSvg(R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="200" height="200">
                  <g id="group">
                    <rect id="child" x="10" y="10" width="20" height="20" fill="red"/>
                  </g>
                  <rect id="other" x="70" y="70" width="20" height="20" fill="blue"/>
                </svg>)svg");

  app.setSelection(elementById("#group"));

  EXPECT_TRUE(tool.clickHitsCurrentSelection(app, Vector2d(20.0, 20.0)))
      << "The shell should dispatch selected-parent hits to the normal drag path, not marquee.";
  EXPECT_FALSE(tool.clickHitsCurrentSelection(app, Vector2d(80.0, 80.0)))
      << "Unselected element hits remain eligible for the delayed marquee path.";
}

TEST_F(SelectToolTest, LockedHitsAreNotImmediateSelectionTargets) {
  loadSvg(R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="200" height="200">
                  <g id="locked_group" data-donner-locked="true">
                    <rect id="locked_child" x="10" y="10" width="40" height="40" fill="red"/>
                  </g>
                  <rect id="free" x="80" y="80" width="30" height="30" fill="blue"/>
                </svg>)svg");

  EXPECT_FALSE(tool.clickHitsImmediatelySelectableElement(app, Vector2d(20.0, 20.0)))
      << "locked canvas hits should be eligible for delayed marquee rather than blocking it";
  EXPECT_TRUE(tool.clickHitsImmediatelySelectableElement(app, Vector2d(90.0, 90.0)));
  EXPECT_FALSE(tool.clickHitsImmediatelySelectableElement(app, Vector2d(160.0, 160.0)));

  app.setSelection(elementById("#locked_group"));
  EXPECT_FALSE(tool.clickHitsCurrentSelection(app, Vector2d(20.0, 20.0)))
      << "a selected locked layer still cannot start an immediate canvas drag";
}

TEST_F(SelectToolTest, QuickClickOnUnselectedBackgroundStillSelectsIt) {
  loadSvg(R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="200" height="200">
                  <rect id="background" x="0" y="0" width="200" height="200" fill="white"/>
                </svg>)svg");

  tool.onMouseDown(app, Vector2d(5.0, 5.0), MouseModifiers{});
  tool.onMouseUp(app, Vector2d(5.0, 5.0));

  ASSERT_EQ(app.selectedElements().size(), 1u);
  EXPECT_THAT(selectedElementIds(), testing::ElementsAre("background"));
}

TEST_F(SelectToolTest, MarqueeUsesShapeIntersectionNotShapeBounds) {
  loadSvg(R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="120" height="120">
                  <path id="triangle" d="M 10 10 L 100 10 L 10 100 Z" fill="red"/>
                </svg>)svg");

  tool.onMouseDown(app, Vector2d(80.0, 80.0), MouseModifiers{});
  tool.onMouseMove(app, Vector2d(90.0, 90.0), /*buttonHeld=*/true);
  tool.onMouseUp(app, Vector2d(90.0, 90.0));

  EXPECT_TRUE(app.selectedElements().empty())
      << "The marquee overlaps the triangle AABB but not the filled triangle.";
}

TEST_F(SelectToolTest, MarqueeReleaseSkipsLockedElements) {
  loadSvg(R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="140" height="140">
                  <rect id="locked" data-donner-locked="true"
                        x="0" y="0" width="60" height="60" fill="red"/>
                  <rect id="target" x="80" y="80" width="30" height="30" fill="blue"/>
                </svg>)svg");

  tool.beginMarquee(app, Vector2d(20.0, 20.0), /*additive=*/false);
  tool.onMouseMove(app, Vector2d(120.0, 120.0), /*buttonHeld=*/true);
  tool.onMouseUp(app, Vector2d(120.0, 120.0));

  ASSERT_EQ(app.selectedElements().size(), 1u);
  EXPECT_THAT(selectedElementIds(), testing::ElementsAre("target"));
}

TEST_F(SelectToolTest, MarqueeDoesNotSelectShapeThatContainsDragBox) {
  loadSvg(R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="200" height="200">
                  <rect id="background" x="0" y="0" width="200" height="200" fill="white"/>
                  <rect id="target" x="70" y="70" width="20" height="20" fill="red"/>
                </svg>)svg");

  tool.beginMarquee(app, Vector2d(65.0, 65.0), /*additive=*/false);
  tool.onMouseMove(app, Vector2d(95.0, 95.0), /*buttonHeld=*/true);
  tool.onMouseUp(app, Vector2d(95.0, 95.0));

  ASSERT_EQ(app.selectedElements().size(), 1u);
  EXPECT_THAT(selectedElementIds(), testing::ElementsAre("target"));
}

TEST_F(SelectToolTest, MarqueeGrowsToCoverDraggedRect) {
  tool.onMouseDown(app, Vector2d(60.0, 60.0), MouseModifiers{});
  tool.onMouseMove(app, Vector2d(150.0, 130.0), /*buttonHeld=*/true);

  ASSERT_TRUE(tool.marqueeRect().has_value());
  const Box2d rect = *tool.marqueeRect();
  EXPECT_DOUBLE_EQ(rect.topLeft.x, 60.0);
  EXPECT_DOUBLE_EQ(rect.topLeft.y, 60.0);
  EXPECT_DOUBLE_EQ(rect.bottomRight.x, 150.0);
  EXPECT_DOUBLE_EQ(rect.bottomRight.y, 130.0);
}

TEST_F(SelectToolTest, MarqueeNormalizesUpwardDrag) {
  // Drag *up and left* - marquee should still produce a normalized
  // rect with topLeft having the smaller coordinates.
  tool.onMouseDown(app, Vector2d(150.0, 150.0), MouseModifiers{});
  tool.onMouseMove(app, Vector2d(60.0, 60.0), /*buttonHeld=*/true);

  const Box2d rect = *tool.marqueeRect();
  EXPECT_DOUBLE_EQ(rect.topLeft.x, 60.0);
  EXPECT_DOUBLE_EQ(rect.topLeft.y, 60.0);
  EXPECT_DOUBLE_EQ(rect.bottomRight.x, 150.0);
  EXPECT_DOUBLE_EQ(rect.bottomRight.y, 150.0);
}

TEST_F(SelectToolTest, MarqueeReleaseSelectsIntersectingElements) {
  // Marquee that covers both r1 (10..30) and r2 (100..140).
  tool.onMouseDown(app, Vector2d(0.0, 0.0), MouseModifiers{});
  tool.onMouseMove(app, Vector2d(200.0, 200.0), /*buttonHeld=*/true);
  tool.onMouseUp(app, Vector2d(200.0, 200.0));

  EXPECT_FALSE(tool.isMarqueeing());
  EXPECT_FALSE(tool.marqueeRect().has_value());
  EXPECT_EQ(app.selectedElements().size(), 2u);
}

TEST_F(SelectToolTest, MarqueeReleaseSelectsOneWhenOnlyOneIntersects) {
  tool.onMouseDown(app, Vector2d(0.0, 0.0), MouseModifiers{});
  tool.onMouseMove(app, Vector2d(50.0, 50.0), /*buttonHeld=*/true);
  tool.onMouseUp(app, Vector2d(50.0, 50.0));

  ASSERT_EQ(app.selectedElements().size(), 1u);
  EXPECT_THAT(selectedElementIds(), testing::ElementsAre("r1"));
}

TEST_F(SelectToolTest, MarqueeReleaseSelectsZeroWhenEmpty) {
  // A marquee that doesn't touch any element should leave the
  // selection empty (it was cleared on mouseDown).
  tool.onMouseDown(app, Vector2d(60.0, 60.0), MouseModifiers{});
  tool.onMouseMove(app, Vector2d(80.0, 80.0), /*buttonHeld=*/true);
  tool.onMouseUp(app, Vector2d(80.0, 80.0));
  EXPECT_TRUE(app.selectedElements().empty());
}

TEST_F(SelectToolTest, PlainDragFromEmptySpaceWithExistingSelectionStartsMarquee) {
  app.setSelection(elementById("#r1"));
  ASSERT_TRUE(app.hasSelection());

  tool.onMouseDown(app, Vector2d(60.0, 60.0), MouseModifiers{});
  EXPECT_TRUE(tool.isMarqueeing());
  ASSERT_TRUE(tool.marqueeRect().has_value());
  EXPECT_FALSE(app.hasSelection()) << "plain non-additive marquee clears the existing selection";

  tool.onMouseMove(app, Vector2d(140.0, 140.0), /*buttonHeld=*/true);
  tool.onMouseUp(app, Vector2d(140.0, 140.0));

  EXPECT_FALSE(tool.isMarqueeing());
  EXPECT_FALSE(tool.marqueeRect().has_value());
  ASSERT_EQ(app.selectedElements().size(), 1u);
  EXPECT_THAT(selectedElementIds(), testing::ElementsAre("r2"));
}

TEST_F(SelectToolTest, PlainDragStartingOnSelectedShapeDoesNotStartMarquee) {
  app.setSelection(elementById("#r1"));
  ASSERT_TRUE(app.hasSelection());

  tool.onMouseDown(app, Vector2d(15.0, 15.0), MouseModifiers{});

  EXPECT_TRUE(tool.isDragging());
  EXPECT_FALSE(tool.isMarqueeing());
  EXPECT_FALSE(tool.marqueeRect().has_value());
}

TEST_F(SelectToolTest, BeginMarqueeWithExistingSelectionClearsAndStartsNonAdditive) {
  app.setSelection(elementById("#r1"));
  ASSERT_TRUE(app.hasSelection());

  tool.beginMarquee(app, Vector2d(60.0, 60.0), /*additive=*/false);
  EXPECT_TRUE(tool.isMarqueeing());
  ASSERT_TRUE(tool.marqueeRect().has_value());
  EXPECT_FALSE(app.hasSelection());

  app.setSelection(elementById("#r1"));
  tool.beginMarquee(app, Vector2d(60.0, 60.0), /*additive=*/true);
  EXPECT_TRUE(tool.isMarqueeing());
  ASSERT_TRUE(tool.marqueeRect().has_value());
  EXPECT_TRUE(app.hasSelection());
}

TEST_F(SelectToolTest, ShiftMarqueeAppendsToSelection) {
  // Pre-select r1.
  tool.onMouseDown(app, Vector2d(15.0, 15.0), MouseModifiers{});
  tool.onMouseUp(app, Vector2d(15.0, 15.0));
  ASSERT_EQ(app.selectedElements().size(), 1u);

  // Shift+marquee over r2.
  MouseModifiers shift;
  shift.shift = true;
  tool.onMouseDown(app, Vector2d(95.0, 95.0), shift);
  tool.onMouseMove(app, Vector2d(145.0, 145.0), /*buttonHeld=*/true);
  tool.onMouseUp(app, Vector2d(145.0, 145.0));

  // Both should now be selected.
  EXPECT_EQ(app.selectedElements().size(), 2u);
}

TEST_F(SelectToolTest, ShiftMarqueeOverAlreadySelectedDoesNotDuplicate) {
  // Pre-select both.
  tool.onMouseDown(app, Vector2d(15.0, 15.0), MouseModifiers{});
  tool.onMouseUp(app, Vector2d(15.0, 15.0));
  MouseModifiers shift;
  shift.shift = true;
  tool.onMouseDown(app, Vector2d(120.0, 120.0), shift);
  tool.onMouseUp(app, Vector2d(120.0, 120.0));
  ASSERT_EQ(app.selectedElements().size(), 2u);

  // Shift+marquee over r1 (already selected). `addToSelection` is
  // idempotent, so the size shouldn't grow.
  tool.onMouseDown(app, Vector2d(0.0, 0.0), shift);
  tool.onMouseMove(app, Vector2d(50.0, 50.0), /*buttonHeld=*/true);
  tool.onMouseUp(app, Vector2d(50.0, 50.0));
  EXPECT_EQ(app.selectedElements().size(), 2u);
}

// ── Multi-select drag ───────────────────────────────────────────────────────
//
// Multi-select drag: when a user clicks and drags on an element that's
// already in a multi-element selection, every selected element moves in
// lockstep. This covers the marquee → click-drag flow, undo semantics, and
// the "clicking an unselected element collapses selection" escape hatch.

TEST_F(SelectToolTest, MultiSelectDragMovesAllSelectedElements) {
  // Marquee-select both rects.
  app.setSelection(std::vector<svg::SVGElement>{elementById("#r1"), elementById("#r2")});
  ASSERT_EQ(app.selectedElements().size(), 2u);

  const Transform2d r1Start = transformOf("#r1");
  const Transform2d r2Start = transformOf("#r2");

  // Click-drag on r1 (an already-selected element). Both should move.
  tool.onMouseDown(app, Vector2d(15.0, 15.0), MouseModifiers{});
  ASSERT_TRUE(tool.isDragging()) << "click on selected element starts a drag";
  EXPECT_EQ(app.selectedElements().size(), 2u)
      << "selection preserved - clicking an already-selected element does not collapse";
  const auto moveGestureBeforeMove = tool.activeGesturePreview();
  ASSERT_TRUE(moveGestureBeforeMove.has_value());
  EXPECT_EQ(moveGestureBeforeMove->kind, SelectTool::ActiveGestureKind::Move);
  EXPECT_FALSE(moveGestureBeforeMove->hasMoved);

  tool.onMouseMove(app, Vector2d(65.0, 45.0), /*buttonHeld=*/true);  // delta (50, 30)
  const auto moveGesture = tool.activeGesturePreview();
  ASSERT_TRUE(moveGesture.has_value());
  EXPECT_EQ(moveGesture->kind, SelectTool::ActiveGestureKind::Move);
  EXPECT_TRUE(moveGesture->hasMoved);
  EXPECT_EQ(moveGesture->currentDocumentDelta, Vector2d(50.0, 30.0));
  tool.onMouseUp(app, Vector2d(65.0, 45.0));
  ASSERT_TRUE(app.flushFrame());

  const Transform2d r1End = transformOf("#r1");
  const Transform2d r2End = transformOf("#r2");
  EXPECT_THAT(TranslationDelta(r1Start, r1End), Vector2NearExact(50.0, 30.0))
      << "r1 should move by the drag delta";
  EXPECT_THAT(TranslationDelta(r2Start, r2End), Vector2NearExact(50.0, 30.0))
      << "r2 should move by the same drag delta";
}

TEST_F(SelectToolTest, ClickOnUnselectedElementCollapsesMultiSelection) {
  // Marquee-select both.
  app.setSelection(std::vector<svg::SVGElement>{elementById("#r1"), elementById("#r2")});
  ASSERT_EQ(app.selectedElements().size(), 2u);

  // Click on r1 - already in selection - the "grab any, move all" case:
  // selection preserved.
  tool.onMouseDown(app, Vector2d(15.0, 15.0), MouseModifiers{});
  EXPECT_EQ(app.selectedElements().size(), 2u);
  tool.onMouseUp(app, Vector2d(15.0, 15.0));

  // Reset to multi-selection. Now click on empty space BETWEEN the rects so
  // the marquee path clears selection. Re-select and then click r1.
  app.setSelection(std::vector<svg::SVGElement>{elementById("#r1"), elementById("#r2")});
  ASSERT_EQ(app.selectedElements().size(), 2u);

  // Now simulate "click on a different selected element" (r2): still preserves.
  tool.onMouseDown(app, Vector2d(120.0, 120.0), MouseModifiers{});
  EXPECT_EQ(app.selectedElements().size(), 2u)
      << "clicking on r2 (also in selection) preserves the whole selection";
  tool.onMouseUp(app, Vector2d(120.0, 120.0));
}

TEST_F(SelectToolTest, SingleSelectionStaysSingleWhenDragged) {
  // Only r1 selected. Click-drag on r1 → single-element drag, no extras.
  app.setSelection(elementById("#r1"));
  ASSERT_EQ(app.selectedElements().size(), 1u);

  const Transform2d r1Start = transformOf("#r1");
  const Transform2d r2Start = transformOf("#r2");

  tool.onMouseDown(app, Vector2d(15.0, 15.0), MouseModifiers{});
  tool.onMouseMove(app, Vector2d(65.0, 45.0), /*buttonHeld=*/true);
  tool.onMouseUp(app, Vector2d(65.0, 45.0));
  ASSERT_TRUE(app.flushFrame());

  const Transform2d r1End = transformOf("#r1");
  const Transform2d r2End = transformOf("#r2");
  EXPECT_THAT(TranslationDelta(r1Start, r1End), Vector2NearExact(50.0, 30.0)) << "r1 moved";
  EXPECT_THAT(TranslationDelta(r2Start, r2End), Vector2NearExact(0.0, 0.0))
      << "r2 did NOT move (not in selection)";
}

TEST_F(SelectToolTest, DragAfterScaleTranslatesInDocumentSpace) {
  auto r1Handle = elementById("#r1").cast<svg::SVGGraphicsElement>();
  r1Handle.setTransform(Transform2d::Scale(2.0));
  app.setSelection(elementById("#r1"));

  const Transform2d r1Start = transformOf("#r1");

  tool.onMouseDown(app, Vector2d(40.0, 40.0), MouseModifiers{});
  tool.onMouseMove(app, Vector2d(70.0, 55.0), /*buttonHeld=*/true);
  tool.onMouseUp(app, Vector2d(70.0, 55.0));
  ASSERT_TRUE(app.flushFrame());

  const Transform2d r1End = transformOf("#r1");
  EXPECT_THAT(r1End,
              TransformIs(2.0, 0.0, 0.0, 2.0, r1Start.data[4] + 30.0, r1Start.data[5] + 15.0));
}

TEST_F(SelectToolTest, DragInsideTransformedAncestorTranslatesInDocumentSpace) {
  loadSvg(kTransformedAncestorSvg);
  app.setSelection(elementById("#target"));

  const Box2d before = worldBoundsOf("#target");
  const Vector2d start = (before.topLeft + before.bottomRight) * 0.5;
  const Vector2d dragDeltaDoc(48.0, 24.0);

  tool.onMouseDown(app, start, MouseModifiers{});
  tool.onMouseMove(app, start + dragDeltaDoc, /*buttonHeld=*/true);
  ASSERT_TRUE(app.flushFrame());

  const Box2d after = worldBoundsOf("#target");
  EXPECT_THAT(after.topLeft - before.topLeft, Vector2NearExact(48.0, 24.0))
      << "a document-space pointer drag must not be rotated again by the ancestor transform";
  EXPECT_THAT(after.bottomRight - before.bottomRight, Vector2NearExact(48.0, 24.0));
}

TEST_F(SelectToolTest, DragInsideSmallScaleAncestorTranslatesInDocumentSpace) {
  loadSvg(kSmallScaleAncestorSvg);
  app.setSelection(elementById("#target"));

  const Box2d before = worldBoundsOf("#target");
  const Vector2d start = (before.topLeft + before.bottomRight) * 0.5;
  const Vector2d dragDeltaDoc(10.0, 5.0);

  tool.onMouseDown(app, start, MouseModifiers{});
  tool.onMouseMove(app, start + dragDeltaDoc, /*buttonHeld=*/true);
  ASSERT_THAT(app.flushFrame(), testing::IsTrue())
      << "An invertible small-scale parent must not discard the drag mutation";

  const Box2d after = worldBoundsOf("#target");
  EXPECT_THAT(after.topLeft - before.topLeft, Vector2NearExact(10.0, 5.0));
  EXPECT_THAT(after.bottomRight - before.bottomRight, Vector2NearExact(10.0, 5.0));
}

TEST_F(SelectToolTest, MultiSelectDragUsesEachParticipantsTransformedParent) {
  loadSvg(kDifferentlyTransformedParentsSvg);
  app.setSelection(std::vector<svg::SVGElement>{elementById("#first"), elementById("#second")});

  const Transform2d documentFromFirstBefore = documentFromElementOf("#first");
  const Transform2d documentFromSecondBefore = documentFromElementOf("#second");
  const Box2d firstBoundsBefore = worldBoundsOf("#first");
  const Box2d secondBoundsBefore = worldBoundsOf("#second");
  const Vector2d start = (firstBoundsBefore.topLeft + firstBoundsBefore.bottomRight) * 0.5;
  const Vector2d dragDeltaDoc(35.0, 18.0);

  tool.onMouseDown(app, start, MouseModifiers{});
  ASSERT_TRUE(tool.isDragging());
  tool.onMouseMove(app, start + dragDeltaDoc, /*buttonHeld=*/true);
  tool.onMouseUp(app, start + dragDeltaDoc);
  ASSERT_TRUE(app.flushFrame());

  const Transform2d dragDocumentFromDocument = Transform2d::Translate(dragDeltaDoc);
  EXPECT_THAT(documentFromElementOf("#first"),
              TransformEq(documentFromFirstBefore * dragDocumentFromDocument));
  EXPECT_THAT(documentFromElementOf("#second"),
              TransformEq(documentFromSecondBefore * dragDocumentFromDocument));
  EXPECT_THAT(worldBoundsOf("#first").topLeft - firstBoundsBefore.topLeft,
              Vector2NearExact(35.0, 18.0));
  EXPECT_THAT(worldBoundsOf("#second").topLeft - secondBoundsBefore.topLeft,
              Vector2NearExact(35.0, 18.0));
}

TEST_F(SelectToolTest, SingularExtraLeavesMultiSelectDomAndPreviewAtPriorTransform) {
  loadSvg(kSingularExtraAncestorSvg);
  app.setSelection(std::vector<svg::SVGElement>{elementById("#primary"), elementById("#singular")});

  const Transform2d primaryBefore = transformOf("#primary");
  const Transform2d singularBefore = transformOf("#singular");
  const Vector2d start(20.0, 20.0);

  tool.onMouseDown(app, start, MouseModifiers{});
  ASSERT_THAT(tool.isDragging(), testing::IsTrue());
  const std::optional<SelectTool::ActiveDragPreview> activeBefore = tool.activeDragPreview();
  const std::optional<SelectTool::ActiveDragPreview> committedBefore =
      tool.documentDragPreview(app);
  ASSERT_THAT(activeBefore, testing::Optional(testing::_));
  ASSERT_THAT(committedBefore, testing::Optional(testing::_));

  tool.onMouseMove(app, start + Vector2d(10.0, 5.0), /*buttonHeld=*/true);

  EXPECT_THAT(app.document().hasPendingMutations(), testing::IsFalse());
  EXPECT_THAT(transformOf("#primary"), TransformEq(primaryBefore));
  EXPECT_THAT(transformOf("#singular"), TransformEq(singularBefore));
  EXPECT_THAT(tool.activeDragPreview()->translation, Vector2NearExact(0.0, 0.0));
  EXPECT_THAT(tool.activeDragPreview()->documentFromCachedDocument, TransformEq(Transform2d()));
  EXPECT_THAT(tool.documentDragPreview(app)->translation, Vector2NearExact(0.0, 0.0));
  EXPECT_THAT(tool.documentDragPreview(app)->documentFromCachedDocument,
              TransformEq(Transform2d()));
}

TEST_F(SelectToolTest, MultiSelectDragPreservesExtraElementTransforms) {
  // Give r2 a prior transform so we can verify its start transform is
  // captured and delta is composed relative to the right starting point.
  auto r2Handle = elementById("#r2").cast<svg::SVGGraphicsElement>();
  r2Handle.setTransform(Transform2d::Translate(Vector2d(5.0, 7.0)));

  app.setSelection(std::vector<svg::SVGElement>{elementById("#r1"), elementById("#r2")});
  ASSERT_EQ(app.selectedElements().size(), 2u);

  const Transform2d r1Start = transformOf("#r1");
  const Transform2d r2Start = transformOf("#r2");
  ASSERT_NEAR(r2Start.data[4], 5.0, 1e-6);  // sanity: r2 starts at translate(5, 7)
  ASSERT_NEAR(r2Start.data[5], 7.0, 1e-6);

  // Drag by (10, 20).
  tool.onMouseDown(app, Vector2d(15.0, 15.0), MouseModifiers{});
  tool.onMouseMove(app, Vector2d(25.0, 35.0), /*buttonHeld=*/true);
  tool.onMouseUp(app, Vector2d(25.0, 35.0));
  ASSERT_TRUE(app.flushFrame());

  const Transform2d r1End = transformOf("#r1");
  const Transform2d r2End = transformOf("#r2");
  EXPECT_THAT(TranslationDelta(r1Start, r1End), Vector2NearExact(10.0, 20.0));
  EXPECT_THAT(TranslationOf(r2End), Vector2NearExact(15.0, 27.0))
      << "r2 delta should be applied to its prior transform";
}

TEST_F(SelectToolTest, MultiSelectDragWithoutMovementLeavesElementsAlone) {
  app.setSelection(std::vector<svg::SVGElement>{elementById("#r1"), elementById("#r2")});
  const Transform2d r1Start = transformOf("#r1");
  const Transform2d r2Start = transformOf("#r2");

  // mouse-down without a real mouse-move (sub-threshold noise).
  tool.onMouseDown(app, Vector2d(15.0, 15.0), MouseModifiers{});
  tool.onMouseMove(app, Vector2d(15.1, 15.1), /*buttonHeld=*/true);  // below 1.0 threshold
  tool.onMouseUp(app, Vector2d(15.1, 15.1));
  app.flushFrame();

  EXPECT_THAT(TranslationDelta(r1Start, transformOf("#r1")), Vector2NearExact(0.0, 0.0))
      << "r1 unchanged by click-without-drag";
  EXPECT_THAT(TranslationDelta(r2Start, transformOf("#r2")), Vector2NearExact(0.0, 0.0))
      << "r2 unchanged";
}

TEST_F(SelectToolTest, MultiSelectDragProducesWritebackForAllElements) {
  app.setSelection(std::vector<svg::SVGElement>{elementById("#r1"), elementById("#r2")});

  tool.onMouseDown(app, Vector2d(15.0, 15.0), MouseModifiers{});
  tool.onMouseMove(app, Vector2d(45.0, 45.0), /*buttonHeld=*/true);
  tool.onMouseUp(app, Vector2d(45.0, 45.0));
  ASSERT_TRUE(app.flushFrame());

  auto writeback = tool.consumeCompletedDragWriteback();
  ASSERT_TRUE(writeback.has_value()) << "primary writeback latched";
  // The extras field carries non-primary elements' writebacks so the source
  // sync path can patch every dragged element in one pass.
  EXPECT_EQ(writeback->extras.size(), 1u) << "one extra writeback for r2";
}

TEST_F(SelectToolTest, MultiSelectDragUsesGroupedCompositedPreview) {
  // Multi-element drags still use one shared document-space transform. Exposing every selected
  // entity in the preview lets the presenter offset cached tiles and overlay chrome in lockstep
  // instead of forcing every pointer frame through a full DOM/render update.
  app.setSelection(std::vector<svg::SVGElement>{elementById("#r1"), elementById("#r2")});

  tool.onMouseDown(app, Vector2d(15.0, 15.0), MouseModifiers{});
  tool.onMouseMove(app, Vector2d(45.0, 45.0), /*buttonHeld=*/true);
  app.flushFrame();

  const auto preview = tool.activeDragPreview();
  ASSERT_TRUE(preview.has_value());
  EXPECT_EQ(preview->entity, elementById("#r1").entity());
  ASSERT_EQ(preview->extraEntities.size(), 1u);
  EXPECT_EQ(preview->extraEntities.front(), elementById("#r2").entity());
  EXPECT_EQ(preview->translation, Vector2d(30.0, 30.0));

  // The DOM write still lands; the preview exists so presentation can stay responsive while async
  // renders catch up.
  EXPECT_NE(transformOf("#r1").data[4], 0.0) << "r1 moved via mutation path";

  tool.onMouseUp(app, Vector2d(45.0, 45.0));
}

TEST_F(SelectToolTest, SingleSelectDragWithCompositingUsesPreview) {
  // Regression guard for the flow that USES the composited preview.
  app.setSelection(elementById("#r1"));

  tool.onMouseDown(app, Vector2d(15.0, 15.0), MouseModifiers{});
  tool.onMouseMove(app, Vector2d(45.0, 45.0), /*buttonHeld=*/true);

  auto preview = tool.activeDragPreview();
  ASSERT_TRUE(preview.has_value()) << "single-element drag with compositing on emits a preview";
  EXPECT_EQ(preview->entity, elementById("#r1").entity());

  tool.onMouseUp(app, Vector2d(45.0, 45.0));
}

// State-machine invariant: if the app's selection is cleared while a
// drag is in progress (e.g. the user hits Esc, a keyboard shortcut
// triggers `clearSelection`, or the tree view fires a deselect), the
// subsequent `onMouseMove` + `onMouseUp` must not crash, must not emit
// a writeback for the dropped selection, and must not leave
// `completedDragWriteback_` carrying a reference to an element that
// isn't the "current" selection anymore.
//
// Prior to the guard landing here, the drag state held a copy of the
// element handle taken at mouse-down, so subsequent drag frames kept
// mutating that element's `transform` attribute even though the app
// no longer considered it selected - users would see the drag
// continue on a ghost, and the writeback at mouse-up would still fire
// against that element, producing a stray undo entry they couldn't
// correlate to any visible selection on screen.
TEST_F(SelectToolTest, SelectionClearedDuringDragDoesNotCrashOrGhostWriteback) {
  app.setSelection(elementById("#r1"));
  tool.onMouseDown(app, Vector2d(15.0, 15.0), MouseModifiers{});
  ASSERT_TRUE(tool.isDragging());
  ASSERT_TRUE(selectionIs("#r1"));

  // First drag frame while selection is still in place.
  tool.onMouseMove(app, Vector2d(30.0, 30.0), /*buttonHeld=*/true);
  EXPECT_TRUE(tool.isDragging());

  // Simulate Esc / tree-view deselect firing mid-gesture.
  app.clearSelection();

  // Subsequent drag frames must not crash and must not start silently
  // mutating some other selection.
  tool.onMouseMove(app, Vector2d(40.0, 40.0), /*buttonHeld=*/true);
  tool.onMouseMove(app, Vector2d(50.0, 50.0), /*buttonHeld=*/true);

  tool.onMouseUp(app, Vector2d(50.0, 50.0));

  // The tool keeps dragging the originally-grabbed element (behavior is
  // "a drag in flight owns its target, independent of the app-level
  // selection") - that's fine as long as the write survives and
  // produces at most ONE undo entry (from this drag's mouseUp commit),
  // not a garbage series tied to the cleared-then-restored selection.
  EXPECT_LE(app.undoTimeline().entryCount(), 1u)
      << "at most one undo entry (from the single completed drag)";
  // Either no completed writeback (drag was cancelled cleanly) or
  // exactly one (drag completed against the original target).
  auto completed = tool.consumeCompletedDragWriteback();
  if (completed.has_value()) {
    EXPECT_EQ(completed->target.elementId, std::optional<RcString>(RcString("r1")))
        << "completed writeback must target the element the drag actually grabbed";
    EXPECT_TRUE(completed->extras.empty());
  }
}

// Verifies the drag state machine against a concurrent canvas-size
// change: the user starts dragging, the window resizes (an ImGui
// layout pass reshapes the render pane), the drag continues, and
// finally completes. The drag must remain robust - cursor positions
// the editor passes in are already in document space (viewport
// conversion happens upstream in `RenderPanePresenter`), so the drag
// state itself should be unaffected by the resize. The test locks in
// that invariant: a resize-in-the-middle drag produces the same final
// transform as a resize-at-the-start drag.
TEST_F(SelectToolTest, CanvasResizeMidDragDoesNotDisturbFinalTransform) {
  app.setSelection(elementById("#r1"));
  tool.onMouseDown(app, Vector2d(15.0, 15.0), MouseModifiers{});
  // First few drag frames at the initial canvas size.
  tool.onMouseMove(app, Vector2d(25.0, 25.0), /*buttonHeld=*/true);
  tool.onMouseMove(app, Vector2d(35.0, 35.0), /*buttonHeld=*/true);

  // Simulate a canvas resize: the editor's ViewportInteractionController
  // would call `document.setCanvasSize(newWidth, newHeight)` which the
  // compositor observes. SelectTool only cares about document-space
  // cursor positions; the test asserts that a resize between drag
  // frames doesn't corrupt the cumulative delta the tool is tracking.
  app.document().document().setCanvasSize(400, 400);

  // Continue the drag at the new canvas size. Same document-space
  // positions - because the caller (RenderPanePresenter) already
  // projects screen coords → doc coords, and the test feeds doc coords
  // directly.
  tool.onMouseMove(app, Vector2d(45.0, 45.0), /*buttonHeld=*/true);
  tool.onMouseMove(app, Vector2d(55.0, 55.0), /*buttonHeld=*/true);
  tool.onMouseUp(app, Vector2d(55.0, 55.0));
  // `onMouseMove` queues `SetTransformCommand` mutations through
  // `editor.applyMutation`; `flushFrame` is what actually applies them
  // to the DOM. Without the flush, `transformOf` reads the pre-drag
  // value (identity) and the test lies about what happened.
  ASSERT_TRUE(app.flushFrame());

  // Expected drag delta: (55, 55) - (15, 15) = (40, 40).
  const Transform2d finalTransform = transformOf("#r1");
  const Vector2d translation = finalTransform.translation();
  EXPECT_NEAR(translation.x, 40.0, 0.01) << "drag delta corrupted by mid-drag canvas resize";
  EXPECT_NEAR(translation.y, 40.0, 0.01) << "drag delta corrupted by mid-drag canvas resize";
}

// Re-drag-of-selected fast path. `tryStartRedragOn
// Selected` doesn't call `EditorApp::hitTest`; it works off
// `SnapshotSelectionWorldBounds` of the currently-selected element.
// EditorShell drops the `!isBusy()` gate for this path so the user
// can re-grab a selected element even while a render is in flight.
TEST_F(SelectToolTest, TryRedragOnSelectedStartsDragWhenClickIsInsideSelectedBounds) {
  // Establish a single-element selection via the normal click path.
  quickClick(Vector2d(15.0, 15.0));
  ASSERT_TRUE(selectionIs("#r1"));
  ASSERT_FALSE(tool.isDragging());

  // Click inside the same element's bounds (still selected). The
  // snapshot-safe re-drag path must start a drag without changing
  // the selection. Pass freshly-snapshotted bounds the way the
  // EditorShell does (in the real flow the bounds come from
  // `SelectionBoundsCache::displayedBoundsDoc` - race-free even if
  // the worker is currently rendering).
  const auto bounds =
      SnapshotSelectionWorldBounds(std::span<const svg::SVGElement>(app.selectedElements()));
  EXPECT_TRUE(tool.tryStartRedragOnSelected(app, Vector2d(20.0, 20.0), MouseModifiers{}, bounds));
  EXPECT_TRUE(tool.isDragging());
  EXPECT_TRUE(selectionIs("#r1"));
}

TEST_F(SelectToolTest, TryRedragOnSelectedAllowsScreenPixelRoundingSlop) {
  app.setSelection(elementById("#r1"));
  const auto bounds =
      SnapshotSelectionWorldBounds(std::span<const svg::SVGElement>(app.selectedElements()));

  MouseModifiers modifiers;
  modifiers.pixelsPerDocUnit = 10.0;

  EXPECT_TRUE(tool.tryStartRedragOnSelected(app, Vector2d(20.0, 9.9), modifiers, bounds))
      << "high-zoom screen-to-document rounding should not defer a selected-object re-drag";
  EXPECT_TRUE(tool.isDragging());
}

TEST_F(SelectToolTest, DragPreviewGenerationChangesForRedragOnSameSelection) {
  app.setSelection(elementById("#r1"));
  tool.onMouseDown(app, Vector2d(15.0, 15.0), MouseModifiers{});
  ASSERT_TRUE(selectionIs("#r1"));
  ASSERT_TRUE(tool.activeDragPreview().has_value());
  const std::uint64_t firstDragGeneration = tool.activeDragPreview()->dragGeneration;
  tool.onMouseUp(app, Vector2d(15.0, 15.0));
  ASSERT_FALSE(tool.isDragging());

  const auto bounds =
      SnapshotSelectionWorldBounds(std::span<const svg::SVGElement>(app.selectedElements()));
  ASSERT_TRUE(tool.tryStartRedragOnSelected(app, Vector2d(20.0, 20.0), MouseModifiers{}, bounds));
  ASSERT_TRUE(tool.activeDragPreview().has_value());

  EXPECT_GT(tool.activeDragPreview()->dragGeneration, firstDragGeneration)
      << "Presentation caches need to distinguish consecutive drags of the same entity.";
}

TEST_F(SelectToolTest, TryRedragOnSelectedReturnsFalseOnShiftClick) {
  tool.onMouseDown(app, Vector2d(15.0, 15.0), MouseModifiers{});
  tool.onMouseUp(app, Vector2d(15.0, 15.0));

  MouseModifiers shift{};
  shift.shift = true;
  const auto bounds =
      SnapshotSelectionWorldBounds(std::span<const svg::SVGElement>(app.selectedElements()));
  // Shift-click must NOT start a re-drag - it toggles selection
  // membership, which requires the full hitTest path.
  EXPECT_FALSE(tool.tryStartRedragOnSelected(app, Vector2d(20.0, 20.0), shift, bounds));
  EXPECT_FALSE(tool.isDragging());
}

// The root `<svg>`'s bounds cover the whole canvas. Re-dragging it from a press inside them would
// keep the root selected for every click, so a child could never be selected from the canvas.
TEST_F(SelectToolTest, TryRedragOnSelectedRefusesTheDocumentRoot) {
  app.setSelection(app.document().document().svgElement());
  const auto bounds =
      SnapshotSelectionWorldBounds(std::span<const svg::SVGElement>(app.selectedElements()));
  ASSERT_FALSE(bounds.empty());

  EXPECT_FALSE(tool.tryStartRedragOnSelected(app, Vector2d(60.0, 60.0), MouseModifiers{}, bounds));
  EXPECT_FALSE(tool.isDragging());
}

TEST_F(SelectToolTest, PressOnEmptyCanvasWithRootSelectedClearsTheSelection) {
  app.setSelection(app.document().document().svgElement());

  tool.onMouseDown(app, Vector2d(60.0, 60.0), MouseModifiers{});
  tool.onMouseUp(app, Vector2d(60.0, 60.0));

  EXPECT_THAT(app.selectedElement(), testing::Eq(std::nullopt));
}

TEST_F(SelectToolTest, TryRedragOnSelectedReturnsFalseWhenNothingSelected) {
  // No prior selection.
  EXPECT_FALSE(app.selectedElement().has_value());
  EXPECT_FALSE(tool.tryStartRedragOnSelected(app, Vector2d(15.0, 15.0), MouseModifiers{},
                                             std::span<const Box2d>{}));
  EXPECT_FALSE(tool.isDragging());
}

TEST_F(SelectToolTest, TryRedragOnSelectedReturnsFalseWhenClickIsOutsideSelectedBounds) {
  // Select r1 at (10,10)..(30,30).
  tool.onMouseDown(app, Vector2d(15.0, 15.0), MouseModifiers{});
  tool.onMouseUp(app, Vector2d(15.0, 15.0));
  ASSERT_TRUE(selectionIs("#r1"));

  const auto bounds =
      SnapshotSelectionWorldBounds(std::span<const svg::SVGElement>(app.selectedElements()));
  // Click on r2's territory (well outside r1).
  EXPECT_FALSE(
      tool.tryStartRedragOnSelected(app, Vector2d(110.0, 110.0), MouseModifiers{}, bounds));
  EXPECT_FALSE(tool.isDragging());
}

// The cache-based fast path must work with
// pre-snapshotted bounds - the EditorShell drops the `!isBusy()`
// gate for it, so a live `SnapshotSelectionWorldBounds` call would
// race the worker. Passing an empty bounds span (e.g. when the
// bounds cache hasn't been refreshed since selection changed) must
// fall through cleanly.
TEST_F(SelectToolTest, TryRedragOnSelectedReturnsFalseOnEmptyCachedBounds) {
  tool.onMouseDown(app, Vector2d(15.0, 15.0), MouseModifiers{});
  tool.onMouseUp(app, Vector2d(15.0, 15.0));
  ASSERT_TRUE(selectionIs("#r1"));

  // Empty bounds span - the EditorShell hits this when the cache's
  // `lastSelection` doesn't match the current selection (cache stale).
  EXPECT_FALSE(tool.tryStartRedragOnSelected(app, Vector2d(20.0, 20.0), MouseModifiers{},
                                             std::span<const Box2d>{}));
  EXPECT_FALSE(tool.isDragging());
}

// The re-drag fast path is reachable from a plain `onMouseDown` too -
// `SnapshotSelectionWorldBounds` returns the geometric bbox of the
// selection (no filter expansion), so any click inside that bbox is
// served by the no-hitTest path. This lets the user re-grab a
// selected `<g>` even when the click lands on a transparent
// interior pixel that `EditorApp::hitTest` wouldn't see.
TEST_F(SelectToolTest, TryRedragOnSelectedHitsTransparentInteriorOfFiltergroup) {
  loadSvg(kCompositeSiblingSvg);
  // Pick anchor via the normal hitTest path first to establish
  // selection. anchor_leaf is at (10,10)..(30,30); a click squarely
  // inside the rect selects #anchor.
  quickClick(Vector2d(15.0, 20.0));
  ASSERT_TRUE(selectionIs("#anchor"));

  // Click inside #anchor's snapshotted world bounds. The fast path
  // re-drags #anchor without consulting `editor.hitTest`. Without it,
  // the caller-side `!isBusy()` drop wouldn't have a safe re-drag
  // path during busy renders.
  const auto anchorBounds =
      SnapshotSelectionWorldBounds(std::span<const svg::SVGElement>(app.selectedElements()));
  EXPECT_TRUE(
      tool.tryStartRedragOnSelected(app, Vector2d(15.0, 20.0), MouseModifiers{}, anchorBounds));
  EXPECT_TRUE(tool.isDragging());
  EXPECT_TRUE(selectionIs("#anchor"));
}

// Regression repro: EditorShell runs the re-drag fast path before the
// idle-gated full hit-test. If the click is inside the selected element's
// cached bounds but a later-painted object is on top at that point, the fast
// path must not keep dragging the behind selection. It should fall through to
// the normal hit-test path so the front object can become selected.
TEST_F(SelectToolTest, RedragFastPathDoesNotStealClickFromFrontOverlappingObject) {
  loadSvg(kOverlappingRectsSvg);
  app.setSelection(elementById("#back"));
  ASSERT_TRUE(selectionIs("#back"));

  const Vector2d overlapPoint(50.0, 50.0);
  auto hit = app.hitTest(overlapPoint);
  ASSERT_TRUE(hit.has_value());
  ASSERT_EQ(hit->id(), "front") << "test setup requires #front to paint above #back";

  SelectionBoundsCache boundsCache;
  const std::uint64_t version = app.document().currentFrameVersion();
  RefreshSelectionBoundsCache(boundsCache, std::span<const svg::SVGElement>(app.selectedElements()),
                              version, version);
  ASSERT_FALSE(boundsCache.displayedBoundsDoc.empty());
  ASSERT_TRUE(boundsCache.displayedBoundsDoc.front().contains(overlapPoint));
  ASSERT_FALSE(boundsCache.displayedOccludingBoundsDoc.empty());
  ASSERT_TRUE(boundsCache.displayedOccludingBoundsDoc.front().contains(overlapPoint));

  EXPECT_FALSE(tool.tryStartRedragOnSelected(app, overlapPoint, MouseModifiers{},
                                             boundsCache.displayedBoundsDoc,
                                             boundsCache.displayedOccludingBoundsDoc))
      << "a busy-frame re-drag fast path must not preempt a topmost hit-test candidate";
  EXPECT_FALSE(tool.isDragging());

  tool.onMouseDown(app, overlapPoint, MouseModifiers{});
  tool.onMouseUp(app, overlapPoint);
  EXPECT_TRUE(selectionIs("#front"));
}

TEST_F(SelectToolTest, DoubleClickEntersGroupWithinLayerAndSelectsHitLeaf) {
  constexpr std::string_view kNestedGroupsSvg =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="120" height="120">
        <g id="outer"><g id="inner"><rect id="leaf" x="10" y="10" width="40" height="40"/></g></g>
        <rect id="outside" x="70" y="10" width="40" height="40"/>
      </svg>)svg";
  loadSvg(kNestedGroupsSvg);

  tool.onMouseDown(app, Vector2d(20, 20), MouseModifiers{.doubleClick = true});
  tool.onMouseUp(app, Vector2d(20, 20));

  ASSERT_TRUE(app.editingScope().has_value());
  EXPECT_EQ(app.editingScope()->id(), "inner");
  EXPECT_TRUE(selectionIs("#leaf"));
  EXPECT_FALSE(app.hitTest(Vector2d(80, 20)).has_value());
}

TEST_F(SelectToolTest, DoubleClickInsideCurrentScopeEntersNestedGroupOnly) {
  constexpr std::string_view kNestedGroupsSvg =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="120" height="120">
        <g id="outer"><g id="inner"><rect id="leaf" x="10" y="10" width="40" height="40"/></g></g>
      </svg>)svg";
  loadSvg(kNestedGroupsSvg);
  ASSERT_TRUE(app.enterGroupEdit(elementById("#outer")));

  tool.onMouseDown(app, Vector2d(20, 20), MouseModifiers{.doubleClick = true});
  tool.onMouseUp(app, Vector2d(20, 20));

  ASSERT_TRUE(app.editingScope().has_value());
  EXPECT_EQ(app.editingScope()->id(), "inner");
  EXPECT_TRUE(selectionIs("#leaf"));
}

TEST_F(SelectToolTest, DoubleClickLayerChildEntersLayerAndMovesOnlyThatChild) {
  loadSvg(R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="120" height="120">
    <g id="lightning"><rect id="bolt" x="10" y="10" width="20" height="20"/>
      <rect id="sibling" x="60" y="10" width="20" height="20"/></g>
  </svg>)svg");

  const Vector2d point(20, 20);
  tool.onMouseDown(app, point, MouseModifiers{.doubleClick = true});
  tool.onMouseUp(app, point);
  ASSERT_THAT(app.editingScope(), testing::Optional(elementById("#lightning")));
  EXPECT_THAT(selectedElementIds(), testing::ElementsAre("bolt"));

  drag(point, Vector2d(27, 23));
  ASSERT_TRUE(app.flushFrame());
  EXPECT_EQ(transformOf("#bolt"), Transform2d::Translate(7, 3));
  EXPECT_EQ(transformOf("#sibling"), Transform2d());
  EXPECT_EQ(transformOf("#lightning"), Transform2d());
}

TEST_F(SelectToolTest, DoubleClickOutsideGroupExitsOnlyTheInnermostFocus) {
  loadSvg(R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="120" height="120">
    <g id="outer"><g id="inner"><rect id="leaf" x="10" y="10" width="20" height="20"/></g>
      <rect id="sibling" x="60" y="10" width="20" height="20"/></g>
  </svg>)svg");
  ASSERT_TRUE(app.enterGroupEdit(elementById("#outer")));
  ASSERT_TRUE(app.enterGroupEdit(elementById("#inner")));
  const Vector2d point(70, 20);
  quickClick(point);
  EXPECT_THAT(app.editingScope(), testing::Optional(elementById("#inner")));
  tool.onMouseDown(app, point, MouseModifiers{.doubleClick = true});
  tool.onMouseUp(app, point);
  EXPECT_THAT(app.editingScope(), testing::Optional(elementById("#outer")));
  EXPECT_THAT(selectedElementIds(), testing::ElementsAre("inner"));
}

TEST_F(SelectToolTest, ClickInsideCompositeEditingScopeDoesNotSelectScope) {
  constexpr std::string_view kCompositeScopeSvg =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="120" height="120">
        <defs><filter id="blur"><feGaussianBlur stdDeviation="1"/></filter></defs>
        <g id="scope" filter="url(#blur)">
          <rect id="leaf" x="10" y="10" width="40" height="40"/>
        </g>
      </svg>)svg";
  loadSvg(kCompositeScopeSvg);
  ASSERT_TRUE(app.enterGroupEdit(elementById("#scope")));

  tool.onMouseDown(app, Vector2d(20, 20), MouseModifiers{});
  tool.onMouseUp(app, Vector2d(20, 20));

  ASSERT_TRUE(app.editingScope().has_value());
  EXPECT_EQ(app.editingScope()->id(), "scope");
  EXPECT_TRUE(selectionIs("#leaf"));
}

TEST_F(SelectToolTest, CornerHandleResizesSelectionFromOppositeCorner) {
  loadSvg(kResizeRectSvg);
  app.setSelection(elementById("#target"));

  tool.onMouseDown(app, Vector2d(60.0, 40.0), MouseModifiers{});
  tool.onMouseMove(app, Vector2d(80.0, 50.0), /*buttonHeld=*/true);
  tool.onMouseUp(app, Vector2d(80.0, 50.0));
  ASSERT_TRUE(app.flushFrame());

  const Box2d bounds = worldBoundsOf("#target");
  EXPECT_NEAR(bounds.topLeft.x, 20.0, 1e-6);
  EXPECT_NEAR(bounds.topLeft.y, 20.0, 1e-6);
  EXPECT_NEAR(bounds.width(), 60.0, 1e-6);
  EXPECT_NEAR(bounds.height(), 30.0, 1e-6);
  ASSERT_TRUE(app.undoTimeline().nextUndoLabel().has_value());
  EXPECT_EQ(*app.undoTimeline().nextUndoLabel(), "Resize element");
}

TEST_F(SelectToolTest, CornerHandleResizeInsideTransformedAncestorUsesDocumentSpace) {
  loadSvg(kTransformedAncestorSvg);
  app.setSelection(elementById("#target"));

  const Transform2d documentFromElementBefore = documentFromElementOf("#target");
  const Box2d boundsBefore = worldBoundsOf("#target");
  const Vector2d anchoredCorner = boundsBefore.topLeft;
  const Vector2d grabbedCorner = boundsBefore.bottomRight;
  const Vector2d resizeDeltaDoc(30.0, 15.0);

  tool.onMouseDown(app, grabbedCorner, MouseModifiers{});
  tool.onMouseMove(app, grabbedCorner + resizeDeltaDoc, /*buttonHeld=*/true);
  const auto resizeGesture = tool.activeGesturePreview();
  ASSERT_TRUE(resizeGesture.has_value());
  ASSERT_EQ(resizeGesture->kind, SelectTool::ActiveGestureKind::Resize);
  tool.onMouseUp(app, grabbedCorner + resizeDeltaDoc);
  ASSERT_TRUE(app.flushFrame());

  const double scaleX = (boundsBefore.width() + resizeDeltaDoc.x) / boundsBefore.width();
  const double scaleY = (boundsBefore.height() + resizeDeltaDoc.y) / boundsBefore.height();
  const Transform2d resizedDocumentFromDocument =
      TransformDocumentAroundPoint(anchoredCorner, Transform2d::Scale(scaleX, scaleY));
  EXPECT_THAT(documentFromElementOf("#target"),
              TransformEq(documentFromElementBefore * resizedDocumentFromDocument));

  const Box2d boundsAfter = worldBoundsOf("#target");
  EXPECT_THAT(boundsAfter.topLeft, Vector2NearExact(anchoredCorner.x, anchoredCorner.y));
  EXPECT_THAT(boundsAfter.bottomRight, Vector2NearExact(grabbedCorner.x + resizeDeltaDoc.x,
                                                        grabbedCorner.y + resizeDeltaDoc.y));
}

TEST_F(SelectToolTest, CornerHandleResizesTextSelection) {
  constexpr std::string_view kTextSvg =
      R"(<svg xmlns="http://www.w3.org/2000/svg" width="200" height="200">
           <text id="label" x="40" y="80" font-size="20" font-family="sans-serif">Hello</text>
         </svg>)";
  loadSvg(kTextSvg);
  app.setSelection(elementById("#label"));

  const std::vector<Box2d> before =
      SnapshotSelectionWorldBounds(std::span<const svg::SVGElement>(app.selectedElements()));
  ASSERT_EQ(before.size(), 1u);
  const Vector2d anchoredCorner = before[0].topLeft;
  const Vector2d grabbedCorner = before[0].bottomRight;

  tool.onMouseDown(app, grabbedCorner, MouseModifiers{});
  tool.onMouseMove(app, grabbedCorner + Vector2d(30.0, 15.0), /*buttonHeld=*/true);
  const auto resizeGesture = tool.activeGesturePreview();
  ASSERT_TRUE(resizeGesture.has_value());
  EXPECT_EQ(resizeGesture->kind, SelectTool::ActiveGestureKind::Resize);
  tool.onMouseUp(app, grabbedCorner + Vector2d(30.0, 15.0));
  ASSERT_TRUE(app.flushFrame());

  const std::vector<Box2d> after =
      SnapshotSelectionWorldBounds(std::span<const svg::SVGElement>(app.selectedElements()));
  ASSERT_EQ(after.size(), 1u);
  EXPECT_NEAR(after[0].topLeft.x, anchoredCorner.x, 1e-3);
  EXPECT_NEAR(after[0].topLeft.y, anchoredCorner.y, 1e-3);
  EXPECT_NEAR(after[0].bottomRight.x, grabbedCorner.x + 30.0, 1e-3);
  EXPECT_NEAR(after[0].bottomRight.y, grabbedCorner.y + 15.0, 1e-3);
  ASSERT_TRUE(app.undoTimeline().nextUndoLabel().has_value());
  EXPECT_EQ(*app.undoTimeline().nextUndoLabel(), "Resize element");
}

TEST_F(SelectToolTest, CornerHandleScalesBoxTextWithTransform) {
  // With the SELECT tool, resize is the normal scale gesture: the element
  // gets a transform and the authored box attributes stay untouched (the
  // text-tool frame resize is the one that rewrites the box).
  constexpr std::string_view kBoxTextSvg =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="400" height="400">
           <text id="label" x="40" y="80" font-size="20" font-family="sans-serif"
                 data-donner-text-box-width="120" data-donner-text-box-height="60">Hi</text>
         </svg>)svg";
  loadSvg(kBoxTextSvg);
  app.setSelection(elementById("#label"));

  const std::vector<Box2d> before =
      SnapshotSelectionWorldBounds(std::span<const svg::SVGElement>(app.selectedElements()));
  ASSERT_EQ(before.size(), 1u);
  // The selection rect is the authored box: (40,60) 120x60.
  ASSERT_NEAR(before[0].topLeft.x, 40.0, 1e-6);
  ASSERT_NEAR(before[0].topLeft.y, 60.0, 1e-6);
  ASSERT_NEAR(before[0].size().x, 120.0, 1e-6);
  ASSERT_NEAR(before[0].size().y, 60.0, 1e-6);

  const Vector2d grabbedCorner = before[0].bottomRight;
  tool.onMouseDown(app, grabbedCorner, MouseModifiers{});
  tool.onMouseMove(app, grabbedCorner + Vector2d(60.0, 30.0), /*buttonHeld=*/true);
  tool.onMouseUp(app, grabbedCorner + Vector2d(60.0, 30.0));
  ASSERT_TRUE(app.flushFrame());

  const svg::SVGElement element = elementById("#label");
  // `setTransform` writes the transform component (the attribute string is
  // reflected by the shell's source writeback, not at this layer).
  const Transform2d transform =
      element.withReadAccess([&element](svg::DocumentReadAccess&, EntityHandle) {
        return element.cast<svg::SVGGraphicsElement>().transform();
      });
  EXPECT_FALSE(transform.isIdentity()) << "select-tool resize must scale via transform";
  const auto widthAttr = element.getAttribute("data-donner-text-box-width");
  ASSERT_TRUE(widthAttr.has_value());
  EXPECT_EQ(*widthAttr, "120");

  const std::vector<Box2d> after =
      SnapshotSelectionWorldBounds(std::span<const svg::SVGElement>(app.selectedElements()));
  ASSERT_EQ(after.size(), 1u);
  EXPECT_NEAR(after[0].bottomRight.x, grabbedCorner.x + 60.0, 1e-3);
  EXPECT_NEAR(after[0].bottomRight.y, grabbedCorner.y + 30.0, 1e-3);
}

TEST_F(SelectToolTest, DragInsideInkBoundsMovesTextSelection) {
  constexpr std::string_view kTextSvg =
      R"(<svg xmlns="http://www.w3.org/2000/svg" width="200" height="200">
           <text id="label" x="40" y="80" font-size="20" font-family="sans-serif">Hello</text>
         </svg>)";
  loadSvg(kTextSvg);
  app.setSelection(elementById("#label"));

  const std::vector<Box2d> before =
      SnapshotSelectionWorldBounds(std::span<const svg::SVGElement>(app.selectedElements()));
  ASSERT_EQ(before.size(), 1u);
  const Vector2d inside = (before[0].topLeft + before[0].bottomRight) * 0.5;

  tool.onMouseDown(app, inside, MouseModifiers{});
  tool.onMouseMove(app, inside + Vector2d(25.0, -10.0), /*buttonHeld=*/true);
  tool.onMouseUp(app, inside + Vector2d(25.0, -10.0));
  ASSERT_TRUE(app.flushFrame());

  const std::vector<Box2d> after =
      SnapshotSelectionWorldBounds(std::span<const svg::SVGElement>(app.selectedElements()));
  ASSERT_EQ(after.size(), 1u);
  EXPECT_NEAR(after[0].topLeft.x, before[0].topLeft.x + 25.0, 1e-3);
  EXPECT_NEAR(after[0].topLeft.y, before[0].topLeft.y - 10.0, 1e-3);
}

TEST_F(SelectToolTest, ResizeUndoRedoRestoresBounds) {
  loadSvg(kResizeRectSvg);
  app.setSelection(elementById("#target"));

  const Box2d startBounds = worldBoundsOf("#target");
  tool.onMouseDown(app, Vector2d(60.0, 40.0), MouseModifiers{});
  tool.onMouseMove(app, Vector2d(80.0, 50.0), /*buttonHeld=*/true);
  tool.onMouseUp(app, Vector2d(80.0, 50.0));
  ASSERT_TRUE(app.flushFrame());
  const Box2d resizedBounds = worldBoundsOf("#target");
  ASSERT_NE(resizedBounds, startBounds);

  app.undo();
  ASSERT_TRUE(app.flushFrame());
  EXPECT_EQ(worldBoundsOf("#target"), startBounds);

  app.redo();
  ASSERT_TRUE(app.flushFrame());
  EXPECT_EQ(worldBoundsOf("#target"), resizedBounds);
}

TEST_F(SelectToolTest, ResizeGestureExposesAffinePreview) {
  loadSvg(kResizeRectSvg);
  app.setSelection(elementById("#target"));

  tool.onMouseDown(app, Vector2d(60.0, 40.0), MouseModifiers{});
  tool.onMouseMove(app, Vector2d(80.0, 50.0), /*buttonHeld=*/true);

  const auto preview = tool.activeDragPreview();
  ASSERT_TRUE(preview.has_value());
  EXPECT_EQ(preview->entity, elementById("#target").entity());
  EXPECT_FALSE(preview->documentFromCachedDocument.isTranslation())
      << "resize preview must carry an affine scale, not just a drag offset";
  const auto resizeGesture = tool.activeGesturePreview();
  ASSERT_TRUE(resizeGesture.has_value());
  EXPECT_EQ(resizeGesture->kind, SelectTool::ActiveGestureKind::Resize);
  EXPECT_TRUE(resizeGesture->hasMoved);
  EXPECT_EQ(resizeGesture->startBoundsDoc, Box2d::FromXYWH(20.0, 20.0, 40.0, 20.0));

  const Vector2d anchoredCorner =
      preview->documentFromCachedDocument.transformPosition(Vector2d(20.0, 20.0));
  const Vector2d activeCorner =
      preview->documentFromCachedDocument.transformPosition(Vector2d(60.0, 40.0));
  EXPECT_NEAR(anchoredCorner.x, 20.0, 1e-6);
  EXPECT_NEAR(anchoredCorner.y, 20.0, 1e-6);
  EXPECT_NEAR(activeCorner.x, 80.0, 1e-6);
  EXPECT_NEAR(activeCorner.y, 50.0, 1e-6);

  tool.onMouseUp(app, Vector2d(80.0, 50.0));
}

TEST_F(SelectToolTest, ShiftCornerResizePreservesAspectRatio) {
  loadSvg(kResizeRectSvg);
  app.setSelection(elementById("#target"));

  MouseModifiers modifiers;
  modifiers.shift = true;
  tool.onMouseDown(app, Vector2d(60.0, 40.0), modifiers);
  tool.onMouseMove(app, Vector2d(80.0, 45.0), /*buttonHeld=*/true, modifiers);
  tool.onMouseUp(app, Vector2d(80.0, 45.0));
  ASSERT_TRUE(app.flushFrame());

  const Box2d bounds = worldBoundsOf("#target");
  EXPECT_NEAR(bounds.width(), 60.0, 1e-6);
  EXPECT_NEAR(bounds.height(), 30.0, 1e-6);
}

TEST_F(SelectToolTest, OptionCornerResizeKeepsCenterFixed) {
  loadSvg(kResizeRectSvg);
  app.setSelection(elementById("#target"));

  MouseModifiers modifiers;
  modifiers.option = true;
  tool.onMouseDown(app, Vector2d(60.0, 40.0), modifiers);
  tool.onMouseMove(app, Vector2d(80.0, 50.0), /*buttonHeld=*/true, modifiers);
  tool.onMouseUp(app, Vector2d(80.0, 50.0));
  ASSERT_TRUE(app.flushFrame());

  const Box2d bounds = worldBoundsOf("#target");
  const Vector2d center = (bounds.topLeft + bounds.bottomRight) * 0.5;
  EXPECT_NEAR(center.x, 40.0, 1e-6);
  EXPECT_NEAR(center.y, 30.0, 1e-6);
  EXPECT_NEAR(bounds.width(), 80.0, 1e-6);
  EXPECT_NEAR(bounds.height(), 40.0, 1e-6);
}

TEST_F(SelectToolTest, ShiftCanToggleAspectConstraintDuringResize) {
  loadSvg(kResizeRectSvg);
  app.setSelection(elementById("#target"));

  tool.onMouseDown(app, Vector2d(60.0, 40.0), MouseModifiers{});
  tool.onMouseMove(app, Vector2d(80.0, 45.0), /*buttonHeld=*/true, MouseModifiers{});
  ASSERT_TRUE(app.flushFrame());
  EXPECT_NEAR(worldBoundsOf("#target").width(), 60.0, 1e-6);
  EXPECT_NEAR(worldBoundsOf("#target").height(), 25.0, 1e-6);

  MouseModifiers shift;
  shift.shift = true;
  tool.onMouseMove(app, Vector2d(80.0, 45.0), /*buttonHeld=*/true, shift);
  tool.onMouseUp(app, Vector2d(80.0, 45.0));
  ASSERT_TRUE(app.flushFrame());

  const Box2d bounds = worldBoundsOf("#target");
  EXPECT_NEAR(bounds.width(), 60.0, 1e-6);
  EXPECT_NEAR(bounds.height(), 30.0, 1e-6);
}

TEST_F(SelectToolTest, OptionCanToggleCenterResizeDuringResize) {
  loadSvg(kResizeRectSvg);
  app.setSelection(elementById("#target"));

  tool.onMouseDown(app, Vector2d(60.0, 40.0), MouseModifiers{});
  tool.onMouseMove(app, Vector2d(80.0, 50.0), /*buttonHeld=*/true, MouseModifiers{});
  ASSERT_TRUE(app.flushFrame());
  Vector2d center = (worldBoundsOf("#target").topLeft + worldBoundsOf("#target").bottomRight) * 0.5;
  EXPECT_NEAR(center.x, 50.0, 1e-6);
  EXPECT_NEAR(center.y, 35.0, 1e-6);

  MouseModifiers option;
  option.option = true;
  tool.onMouseMove(app, Vector2d(80.0, 50.0), /*buttonHeld=*/true, option);
  tool.onMouseUp(app, Vector2d(80.0, 50.0));
  ASSERT_TRUE(app.flushFrame());

  const Box2d bounds = worldBoundsOf("#target");
  center = (bounds.topLeft + bounds.bottomRight) * 0.5;
  EXPECT_NEAR(center.x, 40.0, 1e-6);
  EXPECT_NEAR(center.y, 30.0, 1e-6);
  EXPECT_NEAR(bounds.width(), 80.0, 1e-6);
  EXPECT_NEAR(bounds.height(), 40.0, 1e-6);
}

TEST_F(SelectToolTest, MultiSelectionCornerResizeUsesCombinedBounds) {
  app.setSelection(std::vector<svg::SVGElement>{elementById("#r1"), elementById("#r2")});
  ASSERT_EQ(app.selectedElements().size(), 2u);

  const Box2d r1StartBounds = worldBoundsOf("#r1");
  const Box2d r2StartBounds = worldBoundsOf("#r2");

  tool.onMouseDown(app, Vector2d(140.0, 140.0), MouseModifiers{});
  tool.onMouseMove(app, Vector2d(270.0, 270.0), /*buttonHeld=*/true);
  tool.onMouseUp(app, Vector2d(270.0, 270.0));
  ASSERT_TRUE(app.flushFrame());

  const Box2d r1Bounds = worldBoundsOf("#r1");
  const Box2d r2Bounds = worldBoundsOf("#r2");
  EXPECT_NEAR(r1Bounds.topLeft.x, 10.0, 1e-6);
  EXPECT_NEAR(r1Bounds.topLeft.y, 10.0, 1e-6);
  EXPECT_NEAR(r1Bounds.width(), 40.0, 1e-6);
  EXPECT_NEAR(r1Bounds.height(), 40.0, 1e-6);
  EXPECT_NEAR(r2Bounds.topLeft.x, 190.0, 1e-6);
  EXPECT_NEAR(r2Bounds.topLeft.y, 190.0, 1e-6);
  EXPECT_NEAR(r2Bounds.width(), 80.0, 1e-6);
  EXPECT_NEAR(r2Bounds.height(), 80.0, 1e-6);
  EXPECT_EQ(app.undoTimeline().entryCount(), 1u)
      << "one UI undo should revert the whole multi-selection resize";
  ASSERT_TRUE(app.undoTimeline().nextUndoLabel().has_value());
  EXPECT_EQ(*app.undoTimeline().nextUndoLabel(), "Resize elements");

  app.undo();
  ASSERT_TRUE(app.flushFrame());
  EXPECT_EQ(worldBoundsOf("#r1"), r1StartBounds);
  EXPECT_EQ(worldBoundsOf("#r2"), r2StartBounds);

  app.redo();
  ASSERT_TRUE(app.flushFrame());
  EXPECT_EQ(worldBoundsOf("#r1"), r1Bounds);
  EXPECT_EQ(worldBoundsOf("#r2"), r2Bounds);
}

TEST_F(SelectToolTest, RotateZoneRotatesAroundSelectionCenter) {
  tool.onMouseDown(app, Vector2d(15.0, 15.0), MouseModifiers{});
  tool.onMouseUp(app, Vector2d(15.0, 15.0));
  ASSERT_TRUE(selectionIs("#r1"));

  tool.onMouseDown(app, Vector2d(44.0, 20.0), MouseModifiers{});
  tool.onMouseMove(app, Vector2d(20.0, 44.0), /*buttonHeld=*/true);
  const auto rotateGesture = tool.activeGesturePreview();
  ASSERT_TRUE(rotateGesture.has_value());
  EXPECT_EQ(rotateGesture->kind, SelectTool::ActiveGestureKind::Rotate);
  EXPECT_EQ(rotateGesture->corner, SelectionTransformCorner::TopRight);
  EXPECT_TRUE(rotateGesture->hasMoved);
  tool.onMouseUp(app, Vector2d(20.0, 44.0));
  ASSERT_TRUE(app.flushFrame());

  const Transform2d transform = transformOf("#r1");
  EXPECT_THAT(transform, TransformIs(0.0, 1.0, -1.0, 0.0, 40.0, 0.0));
  ASSERT_TRUE(app.undoTimeline().nextUndoLabel().has_value());
  EXPECT_EQ(*app.undoTimeline().nextUndoLabel(), "Rotate element");
}

TEST_F(SelectToolTest, RotateInsideTransformedAncestorUsesDocumentSpace) {
  loadSvg(kTransformedAncestorSvg);
  app.setSelection(elementById("#target"));

  const Transform2d documentFromElementBefore = documentFromElementOf("#target");
  const Box2d boundsBefore = worldBoundsOf("#target");
  const Vector2d center = (boundsBefore.topLeft + boundsBefore.bottomRight) * 0.5;
  const Vector2d topRight(boundsBefore.bottomRight.x, boundsBefore.topLeft.y);
  const Vector2d rotateStart = topRight + Vector2d(14.0, -10.0);
  const Transform2d rotatedDocumentFromDocument =
      TransformDocumentAroundPoint(center, Transform2d::Rotate(MathConstants<double>::kHalfPi));
  const Vector2d rotateEnd = rotatedDocumentFromDocument.transformPosition(rotateStart);

  tool.onMouseDown(app, rotateStart, MouseModifiers{});
  tool.onMouseMove(app, rotateEnd, /*buttonHeld=*/true);
  const auto rotateGesture = tool.activeGesturePreview();
  ASSERT_TRUE(rotateGesture.has_value());
  ASSERT_EQ(rotateGesture->kind, SelectTool::ActiveGestureKind::Rotate);
  tool.onMouseUp(app, rotateEnd);
  ASSERT_TRUE(app.flushFrame());

  EXPECT_THAT(documentFromElementOf("#target"),
              TransformEq(documentFromElementBefore * rotatedDocumentFromDocument));
}

TEST_F(SelectToolTest, ActiveRotationBoundsPreviewClearsOnMouseUp) {
  tool.onMouseDown(app, Vector2d(15.0, 15.0), MouseModifiers{});
  tool.onMouseUp(app, Vector2d(15.0, 15.0));
  ASSERT_TRUE(selectionIs("#r1"));

  tool.onMouseDown(app, Vector2d(44.0, 20.0), MouseModifiers{});
  tool.onMouseMove(app, Vector2d(20.0, 44.0), /*buttonHeld=*/true);
  EXPECT_TRUE(tool.activeTransformBoundsPreview().has_value());

  tool.onMouseUp(app, Vector2d(20.0, 44.0));
  EXPECT_FALSE(tool.activeTransformBoundsPreview().has_value())
      << "rotation chrome must switch back to axis-aligned bounds immediately on release";
}

TEST_F(SelectToolTest, ActiveMoveExposesGestureOwnedBoundsPreview) {
  tool.onMouseDown(app, Vector2d(15.0, 15.0), MouseModifiers{});
  tool.onMouseMove(app, Vector2d(35.0, 25.0), /*buttonHeld=*/true);

  const auto boundsPreview = tool.activeTransformBoundsPreview();
  ASSERT_TRUE(boundsPreview.has_value());
  EXPECT_EQ(boundsPreview->startBoundsDoc, Box2d::FromXYWH(10.0, 10.0, 20.0, 20.0));
  EXPECT_THAT(boundsPreview->documentFromStartDocument,
              TransformIs(1.0, 0.0, 0.0, 1.0, 20.0, 10.0));
}

TEST_F(SelectToolTest, RotateUndoRedoRestoresTransform) {
  tool.onMouseDown(app, Vector2d(15.0, 15.0), MouseModifiers{});
  tool.onMouseUp(app, Vector2d(15.0, 15.0));
  ASSERT_TRUE(selectionIs("#r1"));
  const Transform2d startTransform = transformOf("#r1");

  tool.onMouseDown(app, Vector2d(44.0, 20.0), MouseModifiers{});
  tool.onMouseMove(app, Vector2d(20.0, 44.0), /*buttonHeld=*/true);
  tool.onMouseUp(app, Vector2d(20.0, 44.0));
  ASSERT_TRUE(app.flushFrame());
  const Transform2d rotatedTransform = transformOf("#r1");
  ASSERT_FALSE(rotatedTransform.isIdentity());

  app.undo();
  ASSERT_TRUE(app.flushFrame());
  const Transform2d undoTransform = transformOf("#r1");
  for (int i = 0; i < 6; ++i) {
    EXPECT_NEAR(undoTransform.data[i], startTransform.data[i], 1e-6);
  }

  app.redo();
  ASSERT_TRUE(app.flushFrame());
  const Transform2d redoTransform = transformOf("#r1");
  for (int i = 0; i < 6; ++i) {
    EXPECT_NEAR(redoTransform.data[i], rotatedTransform.data[i], 1e-6);
  }
}

TEST_F(SelectToolTest, RotateAfterScaleUsesDocumentCenter) {
  auto r1Handle = elementById("#r1").cast<svg::SVGGraphicsElement>();
  r1Handle.setTransform(Transform2d::Scale(2.0));
  app.setSelection(elementById("#r1"));

  tool.onMouseDown(app, Vector2d(60.0, 6.0), MouseModifiers{});
  tool.onMouseMove(app, Vector2d(74.0, 60.0), /*buttonHeld=*/true);
  tool.onMouseUp(app, Vector2d(74.0, 60.0));
  ASSERT_TRUE(app.flushFrame());

  const Transform2d transform = transformOf("#r1");
  const Vector2d localCenter = transform.transformPosition(Vector2d(20.0, 20.0));
  const Vector2d localTopRight = transform.transformPosition(Vector2d(30.0, 10.0));
  EXPECT_NEAR(localCenter.x, 40.0, 1e-6);
  EXPECT_NEAR(localCenter.y, 40.0, 1e-6);
  EXPECT_NEAR(localTopRight.x, 60.0, 1e-6);
  EXPECT_NEAR(localTopRight.y, 60.0, 1e-6);
}

/// Component storage of its own type per \p Index, so a writer adding many of them makes the
/// registry grow its table of storage pools.
template <int Index>
struct WriterStorage {
  int value = Index;
};

/// Adds one \ref WriterStorage per index to \p entity.
template <int... Indices>
void AddWriterStorage(Registry& registry, Entity entity,
                      std::integer_sequence<int, Indices...> /*indices*/) {
  (registry.emplace<WriterStorage<Indices>>(entity), ...);
}

/// The editor reads the active drag preview on its UI thread every frame without document access.
/// Meanwhile the render worker holds write access and, when it promotes the dragged element to a
/// layer of its own, adds component storage to the document's registry.
TEST_F(SelectToolTest, DragPreviewNeedsNoDocumentAccessWhileAWriterAddsStorage) {
  const svg::SVGElement r1 = elementById("#r1");
  const Entity expectedEntity = r1.entityHandle().entity();
  app.setSelection(r1);
  tool.onMouseDown(app, Vector2d(15.0, 15.0), MouseModifiers{});
  tool.onMouseMove(app, Vector2d(50.0, 35.0), /*buttonHeld=*/true);
  ASSERT_TRUE(tool.activeDragPreview().has_value());

  svg::SVGDocument document = app.document().document();
  document.setThreadingMode(svg::ThreadingMode::ConcurrentDom);
  std::atomic<bool> readerStarted = false;
  std::atomic<bool> writerDone = false;
  std::thread writer([document, &readerStarted, &writerDone]() mutable {
    while (!readerStarted.load(std::memory_order_acquire)) {
      std::this_thread::yield();
    }
    document.withWriteAccess([](svg::DocumentWriteAccess& access) {
      Registry& registry = access.registry();
      AddWriterStorage(registry, registry.create(), std::make_integer_sequence<int, 64>{});
    });
    writerDone.store(true, std::memory_order_release);
  });

  int mismatches = 0;
  readerStarted.store(true, std::memory_order_release);
  do {
    const std::optional<SelectTool::ActiveDragPreview> preview = tool.activeDragPreview();
    if (!preview.has_value() || preview->entity != expectedEntity) {
      ++mismatches;
    }
  } while (!writerDone.load(std::memory_order_acquire));
  writer.join();

  EXPECT_EQ(mismatches, 0);
}

TEST(SelectToolImageTest, ClickSelectsAndDragsCrispAndFilteredImagesOverBackgroundRect) {
  constexpr std::string_view kSvg = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="160" height="96" viewBox="0 0 160 96">
      <defs>
        <filter id="blur" x="-50%" y="-50%" width="200%" height="200%">
          <feGaussianBlur stdDeviation="5"/>
        </filter>
      </defs>
      <rect id="bg" width="160" height="96" fill="#141820"/>
      <image id="crisp" x="20" y="24" width="48" height="48"
             href="data:image/gif;base64,R0lGODlhAQABAIABAP8AAP///yH5BAEAAAEALAAAAAABAAEAAAICTAEAOw=="/>
      <image id="blurred" x="92" y="24" width="48" height="48" filter="url(#blur)"
             href="data:image/gif;base64,R0lGODlhAQABAIABAP8AAP///yH5BAEAAAEALAAAAAABAAEAAAICTAEAOw=="/>
    </svg>
  )svg";

  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kSvg));
  SelectTool tool;

  const auto crisp = app.document().document().querySelector("#crisp");
  const auto blurred = app.document().document().querySelector("#blurred");
  ASSERT_TRUE(crisp.has_value());
  ASSERT_TRUE(blurred.has_value());

  // Plain click on the crisp <image> selects it instead of falling through to #bg.
  tool.onMouseDown(app, Vector2d(44.0, 48.0), MouseModifiers{});
  tool.onMouseUp(app, Vector2d(44.0, 48.0));
  EXPECT_THAT(app.selectedElements(), testing::ElementsAre(*crisp));

  // Click and drag on the filtered <image> selects and translates it.
  tool.onMouseDown(app, Vector2d(116.0, 48.0), MouseModifiers{});
  tool.onMouseMove(app, Vector2d(126.0, 58.0), /*buttonHeld=*/true);
  tool.onMouseUp(app, Vector2d(126.0, 58.0));
  ASSERT_TRUE(app.flushFrame());
  EXPECT_THAT(app.selectedElements(), testing::ElementsAre(*blurred));
  const Vector2d translation = blurred->cast<svg::SVGGraphicsElement>().transform().translation();
  EXPECT_NEAR(translation.x, 10.0, 1e-6);
  EXPECT_NEAR(translation.y, 10.0, 1e-6);
}

}  // namespace
}  // namespace donner::editor
