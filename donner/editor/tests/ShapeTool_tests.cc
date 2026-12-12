#include "donner/editor/ShapeTool.h"

#include <cmath>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "donner/base/Box.h"
#include "donner/base/Path.h"
#include "donner/base/Transform.h"
#include "donner/base/tests/BaseTestUtils.h"
#include "donner/editor/EditorApp.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/SVGElement.h"
#include "donner/svg/SVGGraphicsElement.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"

namespace donner::editor {
namespace {

using ::testing::ElementsAre;
using ::testing::HasSubstr;
using ::testing::IsEmpty;
using ::testing::Not;
using ::testing::Optional;

constexpr std::string_view kEmptySvg =
    R"(<svg xmlns="http://www.w3.org/2000/svg" width="200" height="200"></svg>)";

/// Modifier state for a drag step.
MouseModifiers Modifiers(bool shift = false, bool option = false, bool space = false,
                         double pixelsPerDocUnit = 1.0) {
  MouseModifiers modifiers;
  modifiers.shift = shift;
  modifiers.option = option;
  modifiers.space = space;
  modifiers.pixelsPerDocUnit = pixelsPerDocUnit;
  return modifiers;
}

class ShapeToolTest : public ::testing::Test {
protected:
  void SetUp() override { ASSERT_TRUE(app.loadFromString(kEmptySvg)); }

  std::string source() { return std::string(app.document().document().source()); }

  /// Press at `from`, drag to `to` in a few steps and release, all with `modifiers`.
  void Drag(ShapeTool& tool, const Vector2d& from, const Vector2d& to,
            const MouseModifiers& modifiers = Modifiers()) {
    tool.onMouseDown(app, from, modifiers);
    for (int step = 1; step <= 3; ++step) {
      tool.onMouseDrag(app, from + (to - from) * (step / 3.0), modifiers);
      ASSERT_TRUE(app.flushFrame() || !app.document().hasPendingMutations());
    }
    tool.onMouseUp(app, to);
    app.flushFrame();
  }

  /// Ids of \p parent's element children, with "<tag>" for children without an id.
  static std::vector<std::string> ChildLabels(const svg::SVGElement& parent) {
    std::vector<std::string> labels;
    for (std::optional<svg::SVGElement> child = parent.firstChild(); child.has_value();
         child = child->nextSibling()) {
      const std::string id(child->id().str());
      labels.push_back(id.empty() ? "<" + std::string(child->tagName().name.str()) + ">" : id);
    }
    return labels;
  }

  svg::SVGElement byId(std::string_view id) {
    std::optional<svg::SVGElement> element =
        app.document().document().querySelector("#" + std::string(id));
    EXPECT_TRUE(element.has_value()) << "no element #" << id;
    return *element;
  }

  EditorApp app;
  ShapeTool rectangle{ShapeKind::Rectangle};
  ShapeTool ellipse{ShapeKind::Ellipse};
  ShapeTool line{ShapeKind::Line};
};

TEST_F(ShapeToolTest, RectangleDragsCornerToCornerAsOneUndoStep) {
  const std::string before = source();

  Drag(rectangle, Vector2d(40, 60), Vector2d(10, 20));

  EXPECT_THAT(source(), HasSubstr(R"(<rect x="10" y="20" width="30" height="40" )"
                                  R"(style="fill: white; stroke: black; stroke-width: 1")"));
  ASSERT_EQ(app.selectedElements().size(), 1u);
  EXPECT_EQ(app.selectedElements().front().tryType(), svg::ElementType::Rect);
  EXPECT_EQ(app.undoTimeline().entryCount(), 1u);
  EXPECT_THAT(app.undoTimeline().nextUndoLabel(), Optional(std::string("Draw rectangle")));

  app.undo();
  ASSERT_TRUE(app.flushFrame());
  EXPECT_EQ(source(), before);
  app.redo();
  ASSERT_TRUE(app.flushFrame());
  EXPECT_THAT(source(), HasSubstr(R"(<rect x="10" y="20" width="30" height="40")"));
}

TEST_F(ShapeToolTest, ShiftMakesASquareAndOptionDrawsFromTheCenter) {
  Drag(rectangle, Vector2d(10, 10), Vector2d(40, 30), Modifiers(/*shift=*/true));
  EXPECT_THAT(source(), HasSubstr(R"(<rect x="10" y="10" width="30" height="30")"));

  Drag(rectangle, Vector2d(100, 100), Vector2d(110, 120), Modifiers(false, /*option=*/true));
  EXPECT_THAT(source(), HasSubstr(R"(<rect x="90" y="80" width="20" height="40")"));

  Drag(rectangle, Vector2d(150, 150), Vector2d(140, 160), Modifiers(true, true));
  EXPECT_THAT(source(), HasSubstr(R"(<rect x="140" y="140" width="20" height="20")"));
}

TEST_F(ShapeToolTest, EllipseWritesACircleOnlyWhenTheRadiiAreEqual) {
  Drag(ellipse, Vector2d(10, 10), Vector2d(40, 30));
  EXPECT_THAT(source(), HasSubstr(R"(<ellipse cx="25" cy="20" rx="15" ry="10")"));

  Drag(ellipse, Vector2d(100, 100), Vector2d(130, 120), Modifiers(/*shift=*/true));
  EXPECT_THAT(source(), HasSubstr(R"(<circle cx="115" cy="115" r="15")"));
  EXPECT_EQ(app.undoTimeline().entryCount(), 2u);
}

// Pressing and releasing Shift mid-drag swaps the circle and the ellipse in place, so the drag
// still leaves exactly one element and one undo step.
TEST_F(ShapeToolTest, EllipseSwapsElementsInPlaceWhenShiftChangesMidDrag) {
  ASSERT_TRUE(
      app.loadFromString(R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="200" height="200">
      <rect id="below" width="5" height="5"/><rect id="above" width="5" height="5"/>
    </svg>)svg"));
  app.setSelection(byId("below"));
  const std::string before = source();

  ellipse.onMouseDown(app, Vector2d(10, 10), Modifiers());
  ellipse.onMouseDrag(app, Vector2d(40, 30), Modifiers(/*shift=*/true));
  ASSERT_TRUE(app.flushFrame());
  EXPECT_THAT(source(), HasSubstr("<circle"));
  ellipse.onMouseDrag(app, Vector2d(40, 30), Modifiers());
  ASSERT_TRUE(app.flushFrame());
  ellipse.onMouseUp(app, Vector2d(40, 30));
  app.flushFrame();

  EXPECT_THAT(source(), Not(HasSubstr("<circle")));
  EXPECT_THAT(ChildLabels(app.document().document().svgElement()),
              ElementsAre("below", "<ellipse>", "above"));
  EXPECT_EQ(app.undoTimeline().entryCount(), 1u);
  app.undo();
  ASSERT_TRUE(app.flushFrame());
  EXPECT_EQ(source(), before);
}

TEST_F(ShapeToolTest, LineHasNoFillAndShiftConstrainsTo45DegreeSteps) {
  Drag(line, Vector2d(10, 10), Vector2d(40, 30));
  EXPECT_THAT(source(), HasSubstr(R"(<line x1="10" y1="10" x2="40" y2="30" )"
                                  R"(style="stroke: black; stroke-width: 1")"));

  Drag(line, Vector2d(10, 50), Vector2d(40, 52), Modifiers(/*shift=*/true));
  EXPECT_THAT(source(), HasSubstr(R"(<line x1="10" y1="50" x2="40" y2="50")"));

  Drag(line, Vector2d(10, 100), Vector2d(40, 128), Modifiers(/*shift=*/true));
  EXPECT_THAT(source(), HasSubstr(R"(<line x1="10" y1="100" x2="39" y2="129")"))
      << "a near-diagonal snaps to the diagonal with the mean extent";

  Drag(line, Vector2d(100, 100), Vector2d(98, 60), Modifiers(/*shift=*/true));
  EXPECT_THAT(source(), HasSubstr(R"(<line x1="100" y1="100" x2="100" y2="60")"));
}

TEST_F(ShapeToolTest, SpaceMovesTheShapeInsteadOfResizingIt) {
  rectangle.onMouseDown(app, Vector2d(10, 10), Modifiers());
  rectangle.onMouseDrag(app, Vector2d(30, 30), Modifiers());
  rectangle.onMouseDrag(app, Vector2d(40, 35), Modifiers(false, false, /*space=*/true));
  ASSERT_TRUE(app.flushFrame());
  EXPECT_THAT(source(), HasSubstr(R"(<rect x="20" y="15" width="20" height="20")"));

  rectangle.onMouseDrag(app, Vector2d(50, 50), Modifiers());
  rectangle.onMouseUp(app, Vector2d(50, 50));
  ASSERT_TRUE(app.flushFrame());
  EXPECT_THAT(source(), HasSubstr(R"(<rect x="20" y="15" width="30" height="35")"));
  EXPECT_EQ(app.undoTimeline().entryCount(), 1u);
}

TEST_F(ShapeToolTest, EscapeRemovesTheShapeWithNoDocumentChangeOrUndoEntry) {
  const std::string before = source();
  rectangle.onMouseDown(app, Vector2d(10, 10), Modifiers());
  rectangle.onMouseDrag(app, Vector2d(60, 60), Modifiers());
  ASSERT_TRUE(app.flushFrame());
  ASSERT_THAT(source(), HasSubstr("<rect"));
  EXPECT_TRUE(rectangle.ownsKeyboard());

  EXPECT_EQ(rectangle.onKeyDown(app, ToolKey::Escape), ToolKeyResult::HandledWithMutation);
  ASSERT_TRUE(app.flushFrame());
  rectangle.onMouseDrag(app, Vector2d(80, 80), Modifiers());
  rectangle.onMouseUp(app, Vector2d(80, 80));
  app.flushFrame();

  EXPECT_EQ(source(), before);
  EXPECT_EQ(app.undoTimeline().entryCount(), 0u);
  EXPECT_THAT(app.selectedElements(), IsEmpty());
  EXPECT_FALSE(rectangle.hasActiveDrag());
  EXPECT_EQ(rectangle.onKeyDown(app, ToolKey::Escape), ToolKeyResult::Ignored)
      << "with no drag in progress Escape is left to the editor";
}

TEST_F(ShapeToolTest, DragUnderThreeScreenPixelsCreatesNothing) {
  const std::string before = source();

  Drag(rectangle, Vector2d(10, 10), Vector2d(12, 11));
  // Five document units are 2.5 screen pixels at half zoom.
  Drag(rectangle, Vector2d(10, 10), Vector2d(15, 10), Modifiers(false, false, false, 0.5));
  EXPECT_EQ(source(), before);
  EXPECT_EQ(app.undoTimeline().entryCount(), 0u);

  Drag(rectangle, Vector2d(10, 10), Vector2d(11, 10), Modifiers(false, false, false, 4.0));
  EXPECT_THAT(source(), HasSubstr(R"(<rect x="10" y="10" width="1" height="0")"))
      << "one document unit is four screen pixels at 4x zoom";
}

// A shape drawn inside a transformed layer is written in the layer's user space, so its corners
// land under the press and release points.
TEST_F(ShapeToolTest, ShapeInATransformedLayerLandsUnderThePointer) {
  ASSERT_TRUE(
      app.loadFromString(R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="200" height="200">
      <g id="layer" transform="translate(100 50) rotate(30) scale(2)"/>
    </svg>)svg"));
  const Vector2d press(110, 60);
  const Vector2d release(150, 130);

  Drag(rectangle, press, release);

  const svg::SVGElement layer = byId("layer");
  ASSERT_THAT(ChildLabels(layer), ElementsAre("<rect>"));
  const svg::SVGElement rect = *layer.firstChild();
  const auto number = [&rect](std::string_view name) {
    return std::stod(std::string(rect.getAttribute(name).value().str()));
  };
  const Transform2d documentFromLayer = layer.cast<svg::SVGGraphicsElement>().elementFromWorld();
  // The press is one corner and the release the opposite one, both in the layer's space.
  const Vector2d first(number("x"), number("y"));
  const Vector2d second = first + Vector2d(number("width"), number("height"));
  const Transform2d layerFromDocument = documentFromLayer.inverse();
  const Vector2d pressInLayer = layerFromDocument.transformPosition(press);
  const Vector2d releaseInLayer = layerFromDocument.transformPosition(release);
  Box2d expectedBox = Box2d::CreateEmpty(pressInLayer);
  expectedBox.addPoint(releaseInLayer);
  EXPECT_THAT(first, Vector2Near(expectedBox.topLeft.x, expectedBox.topLeft.y));
  EXPECT_THAT(second, Vector2Near(expectedBox.bottomRight.x, expectedBox.bottomRight.y));
}

TEST_F(ShapeToolTest, ShapeGoesDirectlyAboveTheSelectionInItsLayer) {
  ASSERT_TRUE(
      app.loadFromString(R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="200" height="200">
      <g id="back"><rect id="a" width="5" height="5"/><rect id="b" width="5" height="5"/></g>
      <g id="front"/>
    </svg>)svg"));
  app.setSelection(byId("a"));

  Drag(line, Vector2d(10, 10), Vector2d(50, 50));

  EXPECT_THAT(ChildLabels(byId("back")), ElementsAre("a", "<line>", "b"));
  EXPECT_THAT(ChildLabels(byId("front")), IsEmpty());
}

TEST_F(ShapeToolTest, NoShapeWhenEveryContainerIsLocked) {
  ASSERT_TRUE(app.loadFromString(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="200" height="200" data-donner-locked="true"/>)svg"));
  const std::string before = source();

  Drag(ellipse, Vector2d(10, 10), Vector2d(50, 50));

  EXPECT_EQ(source(), before);
  EXPECT_EQ(app.undoTimeline().entryCount(), 0u);
}

TEST_F(ShapeToolTest, UsesTheActivePaint) {
  app.setActiveFill("#112233");
  app.setActiveStroke("#445566");
  app.setActiveStrokeWidth(2.5);

  Drag(ellipse, Vector2d(10, 10), Vector2d(50, 30));
  Drag(line, Vector2d(10, 100), Vector2d(50, 130));

  EXPECT_THAT(source(), HasSubstr(R"(style="fill: #112233; stroke: #445566; stroke-width: 2.5")"));
  EXPECT_THAT(source(), HasSubstr(R"(style="stroke: #445566; stroke-width: 2.5")"));
}

TEST_F(ShapeToolTest, FinishDraftCommitsAShapeMidDrag) {
  EXPECT_FALSE(rectangle.finishDraft(app)) << "no drag in progress";
  rectangle.onMouseDown(app, Vector2d(10, 10), Modifiers());
  rectangle.onMouseDrag(app, Vector2d(30, 40), Modifiers());

  EXPECT_TRUE(rectangle.finishDraft(app));
  app.flushFrame();

  EXPECT_THAT(source(), HasSubstr(R"(<rect x="10" y="10" width="20" height="30")"));
  EXPECT_EQ(app.undoTimeline().entryCount(), 1u);
  EXPECT_FALSE(rectangle.hasActiveDrag());
}

TEST_F(ShapeToolTest, PresentsTheLiveShapeAndAsksForTheCrosshair) {
  EXPECT_THAT(rectangle.hoverCursor(app, Vector2d(5, 5), Modifiers()),
              Optional(EditorCursor::Crosshair));
  EXPECT_FALSE(rectangle.drawsLivePreview());

  rectangle.onMouseDown(app, Vector2d(10, 10), Modifiers());
  rectangle.onMouseDrag(app, Vector2d(30, 40), Modifiers());
  ASSERT_TRUE(app.flushFrame());
  EXPECT_TRUE(rectangle.drawsLivePreview());
  rectangle.onMouseDrag(app, Vector2d(50, 60), Modifiers());

  // The live geometry is ahead of the queued document write.
  const std::shared_ptr<const Path> geometry = rectangle.livePreviewGeometry(app);
  ASSERT_NE(geometry, nullptr);
  EXPECT_EQ(geometry->bounds(), Box2d(Vector2d(10, 10), Vector2d(50, 60)));

  rectangle.onMouseUp(app, Vector2d(50, 60));
  EXPECT_FALSE(rectangle.drawsLivePreview());
  EXPECT_EQ(rectangle.livePreviewGeometry(app), nullptr);
}

TEST(ShapeToolGeometryTest, PathsMatchTheElementGeometry) {
  EXPECT_EQ(ShapeTool::PathFor(ShapeTool::GeometryFor(ShapeKind::Ellipse, Vector2d(0, 0),
                                                      Vector2d(20, 10), Modifiers()))
                .bounds(),
            Box2d(Vector2d(0, 0), Vector2d(20, 10)));
  EXPECT_EQ(ShapeTool::PathFor(ShapeTool::GeometryFor(ShapeKind::Line, Vector2d(5, 5),
                                                      Vector2d(15, 25), Modifiers()))
                .bounds(),
            Box2d(Vector2d(5, 5), Vector2d(15, 25)));
}

}  // namespace
}  // namespace donner::editor
