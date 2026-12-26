#include "donner/editor/EditorApp.h"

#include <array>
#include <chrono>
#include <future>
#include <optional>
#include <ostream>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include "donner/base/EcsRegistry.h"
#include "donner/base/Path.h"
#include "donner/base/RcString.h"
#include "donner/base/tests/BaseTestUtils.h"
#include "donner/base/tests/DomErrorTestUtils.h"
#include "donner/base/tests/RunfileGate.h"
#include "donner/base/tests/ScopedCommaDecimalNumericLocale.h"
#include "donner/base/xml/XMLQualifiedName.h"
#include "donner/editor/SourceSync.h"
#include "donner/svg/DonnerController.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/SVGElement.h"
#include "donner/svg/SVGGeometryElement.h"
#include "donner/svg/SVGGraphicsElement.h"
#include "donner/svg/SVGImageElement.h"
#include "donner/svg/SVGPathElement.h"
#include "donner/svg/SVGPolygonElement.h"
#include "donner/svg/SVGStyleElement.h"
#include "donner/svg/SVGTextElement.h"
#include "donner/svg/SVGTitleElement.h"
#include "donner/svg/properties/PropertyRegistry.h"
#include "donner/svg/text/TextTier.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"

namespace donner::editor {
namespace {

constexpr std::string_view kTrivialSvg =
    R"(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
         <rect id="r1" x="10" y="10" width="20" height="20" fill="red"/>
         <rect id="r2" x="50" y="50" width="20" height="20" fill="blue"/>
       </svg>)";

bool HasCommand(const Path& path, Path::Verb verb) {
  for (const Path::Command& command : path.commands()) {
    if (command.verb == verb) {
      return true;
    }
  }
  return false;
}

void ExpectBoxInside(const Box2d& inner, const Box2d& outer, double tolerance) {
  EXPECT_GE(inner.topLeft.x, outer.topLeft.x - tolerance) << inner << " not inside " << outer;
  EXPECT_GE(inner.topLeft.y, outer.topLeft.y - tolerance) << inner << " not inside " << outer;
  EXPECT_LE(inner.bottomRight.x, outer.bottomRight.x + tolerance)
      << inner << " not inside " << outer;
  EXPECT_LE(inner.bottomRight.y, outer.bottomRight.y + tolerance)
      << inner << " not inside " << outer;
}

bool GeometryContainsDocumentPoint(const svg::SVGElement& element, const Vector2d& point) {
  if (!element.isa<svg::SVGGeometryElement>()) {
    return false;
  }

  const svg::SVGGeometryElement geometry = element.cast<svg::SVGGeometryElement>();
  const std::optional<Path> spline = geometry.computedSpline();
  if (!spline.has_value()) {
    return false;
  }

  const Transform2d documentFromElement = geometry.elementFromWorld();
  const Transform2d elementFromDocument = documentFromElement.inverse();
  const Vector2d elementPoint = elementFromDocument.transformPosition(point);
  return spline->isInside(elementPoint, geometry.getComputedStyle().fillRule.get().value());
}

std::vector<svg::SVGPathElement> RootPathChildren(EditorApp& app) {
  std::vector<svg::SVGPathElement> paths;
  for (std::optional<svg::SVGElement> child = app.document().document().svgElement().firstChild();
       child.has_value(); child = child->nextSibling()) {
    if (child->isa<svg::SVGPathElement>()) {
      paths.push_back(child->cast<svg::SVGPathElement>());
    }
  }
  return paths;
}

std::vector<std::string> PathData(const std::vector<svg::SVGPathElement>& paths) {
  std::vector<std::string> data;
  data.reserve(paths.size());
  for (const svg::SVGPathElement& path : paths) {
    data.emplace_back(path.d());
  }
  return data;
}

template <typename Elements>
std::vector<std::string> ElementIds(const Elements& elements) {
  std::vector<std::string> ids;
  ids.reserve(elements.size());
  for (const auto& element : elements) {
    ids.emplace_back(element.id().str());
  }
  return ids;
}

/// Ids of the document root's element children, in document order.
std::vector<std::string> RootChildIds(EditorApp& app) {
  std::vector<svg::SVGElement> children;
  for (std::optional<svg::SVGElement> child = app.document().document().svgElement().firstChild();
       child.has_value(); child = child->nextSibling()) {
    children.push_back(*child);
  }
  return ElementIds(children);
}

template <typename Elements>
std::vector<std::optional<std::string>> AttributeValues(const Elements& elements,
                                                        std::string_view name) {
  std::vector<std::optional<std::string>> values;
  values.reserve(elements.size());
  for (const auto& element : elements) {
    if (const std::optional<RcString> value = element.getAttribute(name)) {
      values.emplace_back(value->str());
    } else {
      values.emplace_back(std::nullopt);
    }
  }
  return values;
}

std::vector<std::string> SelectedPathData(EditorApp& app) {
  std::vector<std::string> data;
  data.reserve(app.selectedElements().size());
  for (const svg::SVGElement& element : app.selectedElements()) {
    if (element.isa<svg::SVGPathElement>()) {
      data.emplace_back(element.cast<svg::SVGPathElement>().d());
    } else {
      data.emplace_back("<non-path:" + std::string(element.id().str()) + ">");
    }
  }
  return data;
}

std::optional<Vector2d> FindMembershipSample(const svg::SVGElement& first,
                                             const svg::SVGElement& second,
                                             const Box2d& searchBounds, bool expectedFirstInside,
                                             bool expectedSecondInside) {
  const auto matches = [&](const Vector2d& point) {
    return GeometryContainsDocumentPoint(first, point) == expectedFirstInside &&
           GeometryContainsDocumentPoint(second, point) == expectedSecondInside;
  };

  constexpr double kSampleStep = 2.0;
  constexpr std::array<Vector2d, 5> kInteriorProbeOffsets = {
      Vector2d(0.0, 0.0),  Vector2d(0.75, 0.0),  Vector2d(-0.75, 0.0),
      Vector2d(0.0, 0.75), Vector2d(0.0, -0.75),
  };
  for (double y = searchBounds.topLeft.y; y <= searchBounds.bottomRight.y; y += kSampleStep) {
    for (double x = searchBounds.topLeft.x; x <= searchBounds.bottomRight.x; x += kSampleStep) {
      const Vector2d point(x, y);
      bool stable = true;
      for (const Vector2d& offset : kInteriorProbeOffsets) {
        if (!matches(point + offset)) {
          stable = false;
          break;
        }
      }
      if (stable) {
        return point;
      }
    }
  }
  return std::nullopt;
}

TEST(EditorAppTest, QueuedPaintEditAfterStyleRemovalRemainsAfterRemoval) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kTrivialSvg));
  const auto selected = app.document().document().querySelector("#r1");
  ASSERT_THAT(selected, testing::Optional(testing::_));
  app.setSelection(*selected);
  ASSERT_TRUE(app.setStylePropertyOnSelection("fill", "#36c317"));
  app.applyMutation(EditorCommand::RemoveAttributeCommand(*selected, "style"));
  ASSERT_TRUE(app.setStylePropertyOnSelection("stroke", "#f0b429"));
  ASSERT_TRUE(app.flushFrame());
  const auto paint = selected->getAttribute("style");
  ASSERT_THAT(paint, testing::Optional(testing::_));
  EXPECT_EQ(std::string(*paint), "stroke: #f0b429");
}

TEST(EditorAppTest, QueuedSelectionPaintEditsPreserveEarlierProperties) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
      <rect id="target" width="50" height="50" style="fill: white; stroke: black; stroke-width: 5"/>
    </svg>
  )svg"));
  const auto selected = app.document().document().querySelector("#target");
  ASSERT_THAT(selected, testing::Optional(testing::_));
  app.setSelection(*selected);

  ASSERT_TRUE(app.setStylePropertyOnSelection("stroke", "#f0b429"));
  ASSERT_TRUE(app.setStylePropertyOnSelection("fill", "#36c317"));
  ASSERT_TRUE(app.setStrokeWidthOnSelection(8.0));
  ASSERT_TRUE(app.flushFrame());
  const auto paint = selected->getAttribute("style");
  ASSERT_THAT(paint, testing::Optional(testing::_));
  EXPECT_THAT(std::string(*paint), testing::AllOf(testing::HasSubstr("fill: #36c317"),
                                                  testing::HasSubstr("stroke: #f0b429"),
                                                  testing::HasSubstr("stroke-width: 8")));
}

TEST(EditorAppTest, UndoGestureMergesEveryFlushedEditIntoOneEntry) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kTrivialSvg));
  const auto selected = app.document().document().querySelector("#r1");
  ASSERT_THAT(selected, testing::Optional(testing::_));
  app.setSelection(*selected);
  const std::string before(app.document().document().source());

  app.beginUndoGesture("Drag color");
  EXPECT_THAT(app.undoGestureOpen(), testing::IsTrue());
  for (const std::string_view color : {"#101010", "#202020", "#303030"}) {
    const std::string sourceBefore(app.document().document().source());
    ASSERT_TRUE(app.setStylePropertyOnSelection("fill", color));
    app.recordDocumentSourceUndoOnNextFlush("Fill color", *selected, sourceBefore);
    ASSERT_TRUE(app.flushFrame());
  }
  EXPECT_THAT(app.undoTimeline().entryCount(), testing::Eq(0u));
  app.endUndoGesture();
  EXPECT_THAT(app.undoGestureOpen(), testing::IsFalse());
  (void)app.flushFrame();
  const std::string after(app.document().document().source());
  EXPECT_THAT(after, testing::HasSubstr("fill: #303030"));
  EXPECT_THAT(app.undoTimeline().entryCount(), testing::Eq(1u));
  EXPECT_THAT(app.undoTimeline().nextUndoLabel(), testing::Optional(testing::Eq("Drag color")));
  EXPECT_THAT(app.selectedElements(), testing::ElementsAre(*selected));

  app.undo();
  (void)app.flushFrame();
  EXPECT_THAT(std::string(app.document().document().source()), testing::Eq(before));
  app.redo();
  (void)app.flushFrame();
  EXPECT_THAT(std::string(app.document().document().source()), testing::Eq(after));
}

// An invalid value applies the initial value, and undo and redo go back and forth between it and
// the earlier state.
TEST(EditorAppTest, UndoOfInvalidPresentationAttributeRestoresEarlierValue) {
  for (const std::string_view authored : {"", " stroke-width=\"7\""}) {
    SCOPED_TRACE(authored);
    EditorApp app;
    ASSERT_TRUE(
        app.loadFromString("<svg xmlns=\"http://www.w3.org/2000/svg\"><g stroke-width=\"5\">"
                           "<rect id=\"target\"" +
                           std::string(authored) + "/></g></svg>"));
    const auto strokeWidth = [&app] {
      return app.document()
          .document()
          .querySelector("#target")
          .value()
          .getComputedStyle()
          .strokeWidth.get();
    };
    const auto selected = app.document().document().querySelector("#target");
    ASSERT_THAT(selected, testing::Optional(testing::_));
    app.setSelection(*selected);
    const std::string before(app.document().document().source());
    const Lengthd original(authored.empty() ? 5 : 7);
    ASSERT_THAT(strokeWidth(), testing::Optional(original));

    ASSERT_TRUE(app.setAttributeOnSelection("stroke-width", "bogus"));
    app.recordDocumentSourceUndoOnNextFlush("Stroke width", *selected, before);
    ASSERT_TRUE(app.flushFrame());
    EXPECT_THAT(strokeWidth(), testing::Optional(Lengthd(1)));

    app.undo();
    ASSERT_TRUE(app.flushFrame());
    EXPECT_THAT(std::string(app.document().document().source()), testing::Eq(before));
    EXPECT_THAT(strokeWidth(), testing::Optional(original));

    app.redo();
    ASSERT_TRUE(app.flushFrame());
    EXPECT_THAT(strokeWidth(), testing::Optional(Lengthd(1)));
  }
}

TEST(EditorAppTest, RecordingAnUndoGestureChangesTheHistoryRevision) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kTrivialSvg));
  const auto selected = app.document().document().querySelector("#r1");
  ASSERT_THAT(selected, testing::Optional(testing::_));
  app.setSelection(*selected);

  app.beginUndoGesture("Drag color");
  ASSERT_TRUE(app.setStylePropertyOnSelection("fill", "#101010"));
  ASSERT_TRUE(app.flushFrame());
  const std::uint64_t revision = app.undoTimeline().revision();
  app.endUndoGesture();
  (void)app.flushFrame();
  EXPECT_THAT(app.undoTimeline().entryCount(), testing::Eq(1u));
  EXPECT_THAT(app.undoTimeline().revision(), testing::Ne(revision));
}

/// Opens a gesture holding one flushed fill edit, as a held paint slider does.
void OpenFillGesture(EditorApp& app) {
  const auto selected = app.document().document().querySelector("#r1");
  ASSERT_THAT(selected, testing::Optional(testing::_));
  app.setSelection(*selected);
  app.beginUndoGesture("Drag color");
  ASSERT_TRUE(app.setStylePropertyOnSelection("fill", "#101010"));
  ASSERT_TRUE(app.flushFrame());
}

TEST(EditorAppTest, UndoWithAnOpenGestureAndALiveDraftKeepsThemApart) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kTrivialSvg));
  const std::string before(app.document().document().source());
  OpenFillGesture(app);
  const std::string afterGesture(app.document().document().source());

  // Finishing the draft records its own step, which is what this undo removes.
  const bool applied = app.applyHistoryAction(/*undo=*/true, /*draftLive=*/true, [&app] {
    const std::string sourceBefore(app.document().document().source());
    ASSERT_TRUE(app.setStylePropertyOnSelection("stroke", "#202020"));
    app.recordDocumentSourceUndoOnNextFlush("Draw", app.document().document().svgElement(),
                                            sourceBefore);
  });
  (void)app.flushFrame();
  EXPECT_TRUE(applied);
  EXPECT_FALSE(app.undoGestureOpen());
  EXPECT_THAT(std::string(app.document().document().source()), testing::Eq(afterGesture));

  ASSERT_TRUE(app.canUndo());
  EXPECT_THAT(app.undoTimeline().nextUndoLabel(), testing::Optional(testing::Eq("Drag color")));
  app.undo();
  (void)app.flushFrame();
  EXPECT_THAT(std::string(app.document().document().source()), testing::Eq(before));
}

TEST(EditorAppTest, UndoThatDiscardsADraftKeepsAnOpenGestureRecorded) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kTrivialSvg));
  OpenFillGesture(app);
  const std::string afterGesture(app.document().document().source());

  // A discarded draft changes the source without a step; the undo is spent on it.
  const bool applied = app.applyHistoryAction(/*undo=*/true, /*draftLive=*/true, [&app] {
    ASSERT_TRUE(app.setStylePropertyOnSelection("stroke", "#202020"));
  });
  (void)app.flushFrame();
  EXPECT_FALSE(applied);
  EXPECT_FALSE(app.undoGestureOpen());
  EXPECT_THAT(app.undoTimeline().entryCount(), testing::Eq(1u));
  EXPECT_THAT(app.undoTimeline().nextUndoLabel(), testing::Optional(testing::Eq("Drag color")));
  EXPECT_THAT(std::string(app.document().document().source()), testing::Ne(afterGesture));
}

TEST(EditorAppTest, UndoGestureWithoutChangesRecordsNothing) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kTrivialSvg));
  app.beginUndoGesture("Drag color");
  app.endUndoGesture();
  (void)app.flushFrame();
  EXPECT_THAT(app.undoTimeline().entryCount(), testing::Eq(0u));
}

TEST(EditorAppTest, EmptyByDefault) {
  EditorApp app;
  EXPECT_FALSE(app.hasDocument());
  EXPECT_FALSE(app.hasSelection());
  EXPECT_FALSE(app.selectedElement().has_value());
  EXPECT_TRUE(app.structuredEditingEnabled());
}

TEST(EditorAppTest, StructuredEditingKillSwitchCanBeDisabled) {
  EditorApp app;
  ASSERT_TRUE(app.structuredEditingEnabled());

  app.setStructuredEditingEnabled(false);
  EXPECT_FALSE(app.structuredEditingEnabled());

  app.setStructuredEditingEnabled(true);
  EXPECT_TRUE(app.structuredEditingEnabled());
}

TEST(EditorAppTest, LoadFromStringPopulatesDocument) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kTrivialSvg));
  EXPECT_TRUE(app.hasDocument());
  EXPECT_FALSE(app.hasSelection());

  EXPECT_TRUE(app.document().document().querySelector("#r1").has_value());
  EXPECT_TRUE(app.document().document().querySelector("#r2").has_value());
}

TEST(EditorAppTest, LoadFromStringClearsExistingSelection) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kTrivialSvg));

  auto rect = app.document().document().querySelector("#r1");
  ASSERT_TRUE(rect.has_value());
  app.setSelection(*rect);
  EXPECT_TRUE(app.hasSelection());

  ASSERT_TRUE(app.loadFromString(kTrivialSvg));
  EXPECT_FALSE(app.hasSelection());
}

TEST(EditorAppTest, HitTestReturnsTopElementAtPoint) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kTrivialSvg));

  // Inside r1 (10,10 → 30,30).
  auto inR1 = app.hitTest(Vector2d(15.0, 15.0));
  ASSERT_TRUE(inR1.has_value());
  EXPECT_EQ(inR1->id(), "r1");

  // Inside r2 (50,50 → 70,70).
  auto inR2 = app.hitTest(Vector2d(60.0, 60.0));
  ASSERT_TRUE(inR2.has_value());
  EXPECT_EQ(inR2->id(), "r2");

  // Empty space outside both rects.
  auto miss = app.hitTest(Vector2d(80.0, 80.0));
  EXPECT_FALSE(miss.has_value());
}

// A hairline paints half a pixel to each side, so selecting it needs a tolerance that does not
// change with the zoom. Filled edges have none.
TEST(EditorAppTest, HitTestKeepsThinLinesSelectableAtEveryZoom) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="200" height="200">
      <rect id="paper" width="200" height="100" fill="white"/>
      <line id="hairline" x1="10" y1="50" x2="190" y2="50" stroke="black" stroke-width="1"/>
    </svg>)svg"));
  const auto idAt = [&](double y, double pixelsPerDocUnit) -> std::string {
    const auto hit = app.hitTest(Vector2d(100, y), pixelsPerDocUnit);
    return hit ? std::string(hit->id()) : std::string();
  };

  EXPECT_THAT(idAt(52.4, 1.0), testing::Eq("hairline"));
  EXPECT_THAT(idAt(52.6, 1.0), testing::Eq("paper"));
  EXPECT_THAT(idAt(50.9, 4.0), testing::Eq("hairline"));
  EXPECT_THAT(idAt(51.1, 4.0), testing::Eq("paper"));
  EXPECT_THAT(idAt(58.4, 0.25), testing::Eq("hairline"));
  EXPECT_THAT(idAt(58.6, 0.25), testing::Eq("paper"));

  EXPECT_THAT(idAt(101.0, 1.0), testing::IsEmpty());
}

TEST(EditorAppTest, HitTestReachesTheToleranceAroundAGentleCurveAtEveryZoom) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="200" height="200">
      <path id="curve" d="M 20 40 C 45 44.5 95 44.5 120 40" fill="none" stroke="black"
            stroke-width="1"/>
    </svg>)svg"));
  // The stroke's lowest painted point is (70, 43.875).
  constexpr double kPaintedEdge = 43.875;
  for (const double pixelsPerDocUnit : {0.25, 1.0, 4.0}) {
    SCOPED_TRACE(pixelsPerDocUnit);
    const double tolerance = 2.0 / pixelsPerDocUnit;
    EXPECT_THAT(app.hitTest(Vector2d(70, kPaintedEdge + tolerance * 0.95), pixelsPerDocUnit),
                testing::Ne(std::nullopt));
    EXPECT_THAT(app.hitTest(Vector2d(70, kPaintedEdge + tolerance * 1.05), pixelsPerDocUnit),
                testing::Eq(std::nullopt));
  }
}

// The tolerance is measured on the screen, so it is the same on all sides of a line that is scaled
// unevenly.
TEST(EditorAppTest, HitTestToleranceIsEvenAroundAnUnevenlyScaledLine) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="400" height="100">
      <line id="line" x1="1" y1="50" x2="3" y2="50" fill="none" stroke="black" stroke-width="10"
            transform="scale(100 1)"/>
    </svg>)svg"));
  for (const double pixelsPerDocUnit : {0.5, 1.0, 4.0}) {
    SCOPED_TRACE(pixelsPerDocUnit);
    const double tolerance = 2.0 / pixelsPerDocUnit;
    const auto hitsOutside = [&](double distance) {
      return std::array{app.hitTest(Vector2d(200, 55 + distance), pixelsPerDocUnit).has_value(),
                        app.hitTest(Vector2d(300 + distance, 50), pixelsPerDocUnit).has_value()};
    };
    EXPECT_THAT(hitsOutside(tolerance * 0.95), testing::Each(true));
    EXPECT_THAT(hitsOutside(tolerance * 1.05), testing::Each(false));
  }
}

TEST(EditorAppTest, EditingHitTestOverUseContentSelectsTheUseElement) {
  constexpr std::string_view source = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="40" height="40">
      <defs><rect id="tile" width="20" height="20" fill="blue"/></defs>
      <rect id="background" width="40" height="40" fill="#ccc"/>
      <use id="instance" x="10" y="10" href="#tile"/>
    </svg>)svg";
  EditorApp app;
  ASSERT_THAT(app.loadFromString(source), testing::IsTrue());
  const auto hit = app.hitTest(Vector2d(20, 20));
  ASSERT_THAT(hit, testing::Ne(std::nullopt));
  EXPECT_THAT(hit->id(), testing::Eq("instance"));
  const auto background = app.hitTest(Vector2d(5, 5));
  ASSERT_THAT(background, testing::Ne(std::nullopt));
  EXPECT_THAT(background->id(), testing::Eq("background"));
}

// Clicking on rendered text selects it: the pointer contract for text is a
// hit anywhere inside the laid-out glyph ink bounds (including the gaps
// between letters), like any design tool's selection pointer.
TEST(EditorAppTest, EditingHitTestIgnoresPointerEventsWithoutChangingSvgInteraction) {
  constexpr std::string_view source = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="200" height="200">
      <rect id="background" width="200" height="200" fill="#ccc"/>
      <g id="labels" pointer-events="none">
        <text id="label" x="20" y="120" font-size="64">SVG</text>
        <rect id="shape" x="140" y="150" width="30" height="30"/>
      </g>
      <rect id="hidden" x="140" y="10" width="30" height="30"
            visibility="hidden" pointer-events="all"/>
    </svg>)svg";
  EditorApp app;
  ASSERT_THAT(app.loadFromString(source), testing::IsTrue());
  const auto label = app.hitTest(Vector2d(40, 100));
  ASSERT_THAT(label, testing::Ne(std::nullopt));
  EXPECT_THAT(label->id(), testing::Eq("label"));
  const auto shape = app.hitTest(Vector2d(150, 160));
  ASSERT_THAT(shape, testing::Ne(std::nullopt));
  EXPECT_THAT(shape->id(), testing::Eq("shape"));
  const auto hidden = app.hitTest(Vector2d(150, 20));
  ASSERT_THAT(hidden, testing::Ne(std::nullopt));
  EXPECT_THAT(hidden->id(), testing::Eq("background"));

  svg::DonnerController controller(app.document().document());
  const auto interaction = controller.findIntersecting(Vector2d(40, 100));
  ASSERT_THAT(interaction, testing::Ne(std::nullopt));
  EXPECT_THAT(interaction->id(), testing::Eq("background"));
  const auto snapshot = controller.captureHitTest();
  const auto captured = snapshot->findIntersecting(Vector2d(40, 100));
  ASSERT_THAT(captured, testing::Ne(std::nullopt));
  EXPECT_THAT(captured->id(), testing::Eq("background"));

  const auto group = app.document().document().querySelector("#labels");
  ASSERT_THAT(group, testing::Ne(std::nullopt));
  ASSERT_THAT(app.enterGroupEdit(*group), testing::IsTrue());
  const auto scoped = app.hitTest(Vector2d(40, 100));
  ASSERT_THAT(scoped, testing::Ne(std::nullopt));
  EXPECT_THAT(scoped->id(), testing::Eq("label"));
  EXPECT_THAT(std::string(app.document().document().source()), testing::Eq(source));
}

TEST(EditorAppTest, HitTestPicksTextByGlyphInkBounds) {
  constexpr std::string_view kTextSvg =
      R"(<svg xmlns="http://www.w3.org/2000/svg" width="200" height="200">
         <text id="label" x="20" y="120" font-size="64" fill="#0033aa">SVG</text>
       </svg>)";
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kTextSvg));

  // A point on the first glyph's ink (the "S" around x=40, baseline y=120).
  auto onGlyph = app.hitTest(Vector2d(40.0, 100.0));
  ASSERT_TRUE(onGlyph.has_value()) << "clicking on rendered text must hit the <text> element";
  EXPECT_EQ(onGlyph->id(), "label");

  // A point between glyphs but inside the text's ink bounds still hits.
  auto betweenGlyphs = app.hitTest(Vector2d(80.0, 100.0));
  ASSERT_TRUE(betweenGlyphs.has_value());
  EXPECT_EQ(betweenGlyphs->id(), "label");

  // Far from the text: no hit.
  EXPECT_FALSE(app.hitTest(Vector2d(20.0, 180.0)).has_value());
}

// A marquee over rendered text selects it, mirroring the click contract.
TEST(EditorAppTest, MarqueePicksTextByGlyphInkBounds) {
  constexpr std::string_view kTextSvg =
      R"(<svg xmlns="http://www.w3.org/2000/svg" width="200" height="200">
         <text id="label" x="20" y="120" font-size="64" fill="#0033aa">SVG</text>
       </svg>)";
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kTextSvg));

  const auto hits = app.hitTestRect(Box2d(Vector2d(10.0, 40.0), Vector2d(190.0, 140.0)));
  ASSERT_EQ(hits.size(), 1u) << "marquee over text must select the <text> element";
  EXPECT_EQ(hits.front().id(), "label");

  EXPECT_TRUE(app.hitTestRect(Box2d(Vector2d(0.0, 150.0), Vector2d(20.0, 190.0))).empty());
}

TEST(EditorAppTest, HitTestReturnsNulloptWhenNoDocument) {
  EditorApp app;
  EXPECT_FALSE(app.hitTest(Vector2d(0.0, 0.0)).has_value());
}

TEST(EditorAppTest, MarqueeHitTestRectUnderConcurrentDomHoldsAccess) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kTrivialSvg));

  // After the first async render the editor leaves the live document in
  // ConcurrentDom for its lifetime (#615). Marquee selection runs on the UI
  // thread through `hitTestRect`, whose DOM walk (isa / worldBounds /
  // firstChild / nextSibling) hits guarded `ElementAnchor` accessors. Without a
  // scoped access guard around the walk those reads trip the ConcurrentDom
  // release assertion - the marquee path flagged in #619 review.
  app.document().document().setThreadingMode(svg::ThreadingMode::ConcurrentDom);

  // Marquee covering r1 (10,10 → 30,30) but not r2 (50,50 → 70,70).
  const std::vector<svg::SVGGraphicsElement> hits =
      app.hitTestRect(Box2d(Vector2d(0.0, 0.0), Vector2d(40.0, 40.0)));

  ASSERT_EQ(hits.size(), 1u);
  app.document().document().withReadAccess(
      [&](svg::DocumentReadAccess&) { EXPECT_EQ(hits.front().id(), "r1"); });
}

TEST(EditorAppTest, ApplyMutationFlowsThroughDocument) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kTrivialSvg));

  auto rect = app.document().document().querySelector("#r1");
  ASSERT_TRUE(rect.has_value());

  app.applyMutation(
      EditorCommand::SetTransformCommand(*rect, Transform2d::Translate(Vector2d(99.0, 0.0))));

  EXPECT_EQ(app.document().queue().size(), 1u);
  EXPECT_TRUE(app.flushFrame());
  EXPECT_EQ(app.document().queue().size(), 0u);
}

TEST(EditorAppTest, SelectionSetAndClear) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kTrivialSvg));

  auto r1 = app.document().document().querySelector("#r1");
  ASSERT_TRUE(r1.has_value());

  app.setSelection(*r1);
  EXPECT_TRUE(app.hasSelection());
  ASSERT_TRUE(app.selectedElement().has_value());
  EXPECT_TRUE(*app.selectedElement() == *r1);
  EXPECT_EQ(app.selectedElements().size(), 1u);

  app.setSelection(std::nullopt);
  EXPECT_FALSE(app.hasSelection());
  EXPECT_TRUE(app.selectedElements().empty());
}

// Multi-select API: a vector-shaped backing store for shift+click and marquee
// selections, with a single-element compatibility shim for back-compat
// callers like the source-pane highlight and the inspector readout.
TEST(EditorAppTest, MultiSelectionStoresEveryElement) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kTrivialSvg));

  auto r1 = app.document().document().querySelector("#r1");
  auto r2 = app.document().document().querySelector("#r2");
  ASSERT_TRUE(r1.has_value());
  ASSERT_TRUE(r2.has_value());

  app.setSelection(std::vector<svg::SVGElement>{*r1, *r2});
  EXPECT_TRUE(app.hasSelection());
  EXPECT_THAT(ElementIds(app.selectedElements()), ::testing::ElementsAre("r1", "r2"));
  // Single-element compat: returns the *first* element.
  ASSERT_TRUE(app.selectedElement().has_value());
  EXPECT_TRUE(*app.selectedElement() == *r1);

  // clearSelection reads as the natural opposite of "set N elements".
  app.clearSelection();
  EXPECT_FALSE(app.hasSelection());
  EXPECT_TRUE(app.selectedElements().empty());
  EXPECT_FALSE(app.selectedElement().has_value());
}

TEST(EditorAppTest, SelectableElementsReturnsEveryGeometryElement) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kTrivialSvg));

  std::optional<svg::SVGElement> r1 = app.document().document().querySelector("#r1");
  std::optional<svg::SVGElement> r2 = app.document().document().querySelector("#r2");
  ASSERT_TRUE(r1.has_value());
  ASSERT_TRUE(r2.has_value());

  // "Select All" returns both rects regardless of position, in document order - the same selectable
  // set marquee selection uses.
  const std::vector<svg::SVGElement> selectable = app.selectableElements();
  ASSERT_EQ(selectable.size(), 2u);
  EXPECT_EQ(selectable.at(0), *r1);
  EXPECT_EQ(selectable.at(1), *r2);
}

TEST(EditorAppTest, SelectableElementsExcludesNonGeometryNodes) {
  EditorApp app;
  // <defs> and its gradient never render as geometry, so they are not selectable; only the rect is.
  ASSERT_TRUE(app.loadFromString(
      R"(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
           <defs><linearGradient id="grad"/></defs>
           <rect id="r1" x="10" y="10" width="20" height="20" fill="red"/>
         </svg>)"));

  std::optional<svg::SVGElement> r1 = app.document().document().querySelector("#r1");
  ASSERT_TRUE(r1.has_value());

  const std::vector<svg::SVGElement> selectable = app.selectableElements();
  ASSERT_EQ(selectable.size(), 1u);
  EXPECT_EQ(selectable.at(0), *r1);
}

TEST(EditorAppTest, SelectableElementsIsEmptyWithoutDocument) {
  EditorApp app;
  EXPECT_TRUE(app.selectableElements().empty());
}

TEST(EditorAppTest, ToggleInSelectionAddsThenRemoves) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kTrivialSvg));

  auto r1 = app.document().document().querySelector("#r1");
  auto r2 = app.document().document().querySelector("#r2");
  ASSERT_TRUE(r1.has_value());
  ASSERT_TRUE(r2.has_value());

  app.toggleInSelection(*r1);
  EXPECT_THAT(ElementIds(app.selectedElements()), ::testing::ElementsAre("r1"));

  app.toggleInSelection(*r2);
  EXPECT_THAT(ElementIds(app.selectedElements()), ::testing::ElementsAre("r1", "r2"));

  // Toggling an already-selected element removes it without
  // disturbing the other entries.
  app.toggleInSelection(*r1);
  EXPECT_THAT(ElementIds(app.selectedElements()), ::testing::ElementsAre("r2"));

  // Re-toggling brings it back.
  app.toggleInSelection(*r1);
  EXPECT_THAT(ElementIds(app.selectedElements()), ::testing::ElementsAre("r2", "r1"));
}

TEST(EditorAppTest, AddToSelectionIsIdempotent) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kTrivialSvg));

  auto r1 = app.document().document().querySelector("#r1");
  ASSERT_TRUE(r1.has_value());

  app.addToSelection(*r1);
  app.addToSelection(*r1);
  app.addToSelection(*r1);
  EXPECT_EQ(app.selectedElements().size(), 1u);
}

TEST(EditorAppTest, SetAttributeOnSelectionQueuesEverySelectedElement) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kTrivialSvg));

  auto r1 = app.document().document().querySelector("#r1");
  auto r2 = app.document().document().querySelector("#r2");
  ASSERT_TRUE(r1.has_value());
  ASSERT_TRUE(r2.has_value());
  app.setSelection(std::vector<svg::SVGElement>{*r1, *r2});

  ASSERT_TRUE(app.setAttributeOnSelection("fill", "#112233"));
  EXPECT_EQ(app.document().queue().size(), 2u);
  ASSERT_TRUE(app.flushFrame());

  auto updatedR1 = app.document().document().querySelector("#r1");
  auto updatedR2 = app.document().document().querySelector("#r2");
  ASSERT_TRUE(updatedR1.has_value());
  ASSERT_TRUE(updatedR2.has_value());
  EXPECT_EQ(updatedR1->getAttribute("fill"), "#112233");
  EXPECT_EQ(updatedR2->getAttribute("fill"), "#112233");
}

TEST(EditorAppTest, EmptySelectionMutatorsReturnFalseWithoutQueueingCommands) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kTrivialSvg));

  EXPECT_FALSE(app.setAttributeOnSelection("fill", "#112233"));
  EXPECT_FALSE(app.setStylePropertyOnSelection("fill", "#112233"));
  EXPECT_FALSE(app.setStrokeWidthOnSelection(5.0));
  EXPECT_FALSE(app.deleteSelectionWithUndo());
  EXPECT_EQ(app.document().queue().size(), 0u);
}

TEST(EditorAppTest, LockingTheSelectedElementDoesNotReadTheVacatedSelectionSlot) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kTrivialSvg));

  const auto r1 = app.document().document().querySelector("#r1");
  ASSERT_TRUE(r1.has_value());
  app.setSelection(*r1);
  ASSERT_EQ(app.selectedElements().size(), 1u);

  // Passing `selectedElements().front()` hands in a reference that locking then erases.
  // AddressSanitizer catches the resulting stale read; an unsanitized build usually cannot.
  app.setElementLocked(app.selectedElements().front(), true);
  ASSERT_TRUE(app.flushFrame());

  EXPECT_TRUE(app.selectedElements().empty());
  EXPECT_THAT(std::string(app.document().document().source()),
              ::testing::HasSubstr(kLockedAttributeName));
}

TEST(EditorAppTest, DeleteSelectionWithUndoKeepsLockedElementsSelected) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kTrivialSvg));

  auto r1 = app.document().document().querySelector("#r1");
  auto r2 = app.document().document().querySelector("#r2");
  ASSERT_TRUE(r1.has_value());
  ASSERT_TRUE(r2.has_value());

  app.setElementLocked(*r1, true);
  ASSERT_TRUE(app.flushFrame());
  r1 = app.document().document().querySelector("#r1");
  r2 = app.document().document().querySelector("#r2");
  ASSERT_TRUE(r1.has_value());
  ASSERT_TRUE(r2.has_value());

  app.setSelection(std::vector<svg::SVGElement>{*r1, *r2});
  EXPECT_TRUE(app.deleteSelectionWithUndo());
  ASSERT_TRUE(app.flushFrame());

  EXPECT_TRUE(app.document().document().querySelector("#r1").has_value());
  EXPECT_FALSE(app.document().document().querySelector("#r2").has_value());
  ASSERT_EQ(app.selectedElements().size(), 1u);
  EXPECT_EQ(app.selectedElements().front().id(), "r1");
  ASSERT_EQ(app.undoTimeline().entryCount(), 2u) << "the lock and the delete are one entry each";
  ASSERT_TRUE(app.undoTimeline().nextUndoLabel().has_value());
  EXPECT_EQ(*app.undoTimeline().nextUndoLabel(), "Delete element");
}

TEST(EditorAppTest, DeleteSelectionWithUndoRefusesAllLockedSelection) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kTrivialSvg));

  auto r1 = app.document().document().querySelector("#r1");
  ASSERT_TRUE(r1.has_value());
  app.setElementLocked(*r1, true);
  ASSERT_TRUE(app.flushFrame());

  r1 = app.document().document().querySelector("#r1");
  ASSERT_TRUE(r1.has_value());
  app.setSelection(*r1);
  EXPECT_FALSE(app.deleteSelectionWithUndo());
  EXPECT_FALSE(app.flushFrame());
  EXPECT_TRUE(app.document().document().querySelector("#r1").has_value());
  ASSERT_EQ(app.selectedElements().size(), 1u);
  EXPECT_EQ(app.selectedElements().front().id(), "r1");
}

TEST(EditorAppTest, DeleteSelectionWithUndoRefusesDocumentRoot) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kTrivialSvg));
  const std::string sourceBefore(app.document().document().source());

  app.setSelection(app.document().document().svgElement());
  EXPECT_FALSE(app.deleteSelectionWithUndo());
  EXPECT_FALSE(app.flushFrame());

  EXPECT_THAT(app.consumeElementRemoveWritebacks(), ::testing::IsEmpty());
  EXPECT_EQ(app.document().document().source(), sourceBefore);
  EXPECT_THAT(RootChildIds(app), ::testing::ElementsAre("r1", "r2"));
  EXPECT_EQ(app.undoTimeline().entryCount(), 0u);
  EXPECT_THAT(app.document().document().canvasSize(), Vector2Eq(100, 100));
}

TEST(EditorAppTest, UndoOfDeleteRestoresDeletedElementsAndSelection) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kTrivialSvg));
  const std::string sourceBefore(app.document().document().source());
  auto r1 = app.document().document().querySelector("#r1");
  auto r2 = app.document().document().querySelector("#r2");
  ASSERT_TRUE(r1.has_value());
  ASSERT_TRUE(r2.has_value());

  app.setSelection(std::vector<svg::SVGElement>{*r1, *r2});
  ASSERT_TRUE(app.deleteSelectionWithUndo());
  ASSERT_TRUE(app.flushFrame());
  ASSERT_THAT(RootChildIds(app), ::testing::IsEmpty());
  ASSERT_THAT(ElementIds(app.selectedElements()), ::testing::IsEmpty());

  app.undo();
  ASSERT_TRUE(app.flushFrame());
  EXPECT_EQ(app.document().document().source(), sourceBefore);
  EXPECT_THAT(ElementIds(app.selectedElements()), ::testing::ElementsAre("r1", "r2"))
      << "one undo restores the deleted elements and the selection they had";

  app.redo();
  ASSERT_TRUE(app.flushFrame());
  EXPECT_THAT(RootChildIds(app), ::testing::IsEmpty());
  EXPECT_THAT(ElementIds(app.selectedElements()), ::testing::IsEmpty());
}

/// Start position of every character of the element with id "t".
std::vector<Vector2d> TextCharacterStarts(svg::SVGDocument& document) {
  const auto text = document.querySelector("#t").value().cast<svg::SVGTextElement>();
  std::vector<Vector2d> starts;
  for (long i = 0; i < text.getNumberOfChars(); ++i) {
    starts.push_back(text.getStartPositionOfChar(i).value());
  }
  return starts;
}

TEST(EditorAppTest, UndoOfDeletedTspanKeepsTextOrder) {
  const auto source = [](std::string_view content) {
    return "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"200\" height=\"60\">"
           "<text id=\"t\" y=\"40\">" +
           std::string(content) + "</text></svg>";
  };
  const std::string original = source("Hel<tspan id=\"s\">lo</tspan> you");
  const auto expectedStarts = [](const std::string& expected) {
    EditorApp reference;
    EXPECT_TRUE(reference.loadFromString(expected));
    return TextCharacterStarts(reference.document().document());
  };

  EditorApp app;
  ASSERT_TRUE(app.loadFromString(original));
  app.setSelection(app.document().document().querySelector("#s"));
  ASSERT_TRUE(app.deleteSelectionWithUndo());
  ASSERT_TRUE(app.flushFrame());
  const std::vector<Vector2d> deleted = expectedStarts(source("Hel you"));
  ASSERT_THAT(deleted, ::testing::SizeIs(7));
  EXPECT_THAT(TextCharacterStarts(app.document().document()), ::testing::ElementsAreArray(deleted));

  app.undo();
  ASSERT_TRUE(app.flushFrame());
  EXPECT_THAT(app.document().document().source(), ::testing::Eq(original));
  EXPECT_THAT(TextCharacterStarts(app.document().document()),
              ::testing::ElementsAreArray(expectedStarts(original)));

  app.redo();
  ASSERT_TRUE(app.flushFrame());
  EXPECT_THAT(TextCharacterStarts(app.document().document()), ::testing::ElementsAreArray(deleted));
}

// The document inserts an element that was removed before, so its text comes from the element.
TEST(EditorAppTest, UndoAndRedoOfInsertedTextKeepText) {
  constexpr std::string_view kText = R"(<text id="t">Hel<tspan>lo</tspan> &lt;you</text>)";
  const auto source = [](std::string_view first, std::string_view second) {
    return "<svg xmlns=\"http://www.w3.org/2000/svg\"><g id=\"a\">" + std::string(first) +
           "</g><g id=\"b\">" + std::string(second) + "</g></svg>";
  };
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(source(kText, "")));
  svg::SVGDocument& document = app.document().document();
  svg::SVGElement text = document.querySelector("#t").value();
  text.remove();
  document.querySelector("#a")->appendChild(text);
  ASSERT_THAT(document.source(), ::testing::Eq(source(kText, "")));

  ASSERT_TRUE(app.moveElementBefore(text, *document.querySelector("#b"), std::nullopt, "Move"));
  ASSERT_TRUE(app.flushFrame());
  EXPECT_THAT(app.document().document().source(), ::testing::Eq(source("", kText)));

  app.undo();
  ASSERT_TRUE(app.flushFrame());
  EXPECT_THAT(app.document().document().source(), ::testing::Eq(source(kText, "")));

  app.redo();
  ASSERT_TRUE(app.flushFrame());
  EXPECT_THAT(app.document().document().source(), ::testing::Eq(source("", kText)));
}

TEST(EditorAppTest, DeleteSelectionWithUndoKeepsDocumentRootAndDeletesTheRest) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(
      R"(<svg xmlns="http://www.w3.org/2000/svg" id="root" width="100" height="100">
           <rect id="r1" width="20" height="20"/>
           <rect id="r2" x="50" width="20" height="20"/>
         </svg>)"));
  auto r2 = app.document().document().querySelector("#r2");
  ASSERT_THAT(r2, ::testing::Optional(::testing::Property("id", &svg::SVGElement::id, "r2")));

  app.setSelection(std::vector<svg::SVGElement>{app.document().document().svgElement(), *r2});
  EXPECT_TRUE(app.deleteSelectionWithUndo());
  ASSERT_TRUE(app.flushFrame());

  EXPECT_THAT(RootChildIds(app), ::testing::ElementsAre("r1"));
  EXPECT_THAT(ElementIds(app.selectedElements()), ::testing::ElementsAre("root"));
  EXPECT_EQ(app.undoTimeline().entryCount(), 1u);
  EXPECT_THAT(std::string(app.document().document().source()),
              ::testing::HasSubstr(R"(<svg xmlns="http://www.w3.org/2000/svg" id="root")"));
  EXPECT_THAT(app.document().document().canvasSize(), Vector2Eq(100, 100));
}

TEST(EditorAppTest, GeometryMutationQueuesWithoutWaitingForDocumentWriter) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(
      R"(<svg xmlns="http://www.w3.org/2000/svg"><rect id="target" width="10" height="10"/></svg>)"));
  auto element = app.document().document().querySelector("#target");
  ASSERT_TRUE(element.has_value());
  app.document().document().setThreadingMode(svg::ThreadingMode::ConcurrentDom);
  const Transform2d transform = Transform2d::Translate({20.0, 30.0});
  std::promise<void> writerReady;
  std::promise<void> releaseWriter;
  auto release = releaseWriter.get_future();
  auto writer = std::async(std::launch::async, [&] {
    auto access = app.document().document().writeAccess();
    writerReady.set_value();
    release.wait();
  });
  writerReady.get_future().wait();
  auto queued = std::async(std::launch::async, [&] {
    app.applyMutation(EditorCommand::SetTransformCommand(*element, transform));
  });
  const auto status = queued.wait_for(std::chrono::milliseconds(100));
  releaseWriter.set_value();
  writer.get();
  queued.get();
  EXPECT_EQ(status, std::future_status::ready);
  EXPECT_TRUE(app.flushFrame());
  EXPECT_THAT(element->cast<svg::SVGGraphicsElement>().transform(), testing::Eq(transform));
  EXPECT_TRUE(app.isDirty());
}

TEST(EditorAppTest, DeferredLayerLockCheckStillRejectsLockedGeometryAndDeletion) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(R"(<svg xmlns="http://www.w3.org/2000/svg">
    <g data-donner-locked="true"><rect id="target" width="10" height="10"/></g></svg>)"));
  auto element = app.document().document().querySelector("#target");
  ASSERT_TRUE(element.has_value());
  ASSERT_FALSE(app.isDirty());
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
  auto queued = std::async(std::launch::async, [&] {
    app.applyMutation(
        EditorCommand::SetTransformCommand(*element, Transform2d::Translate({20.0, 30.0})));
    app.applyMutation(EditorCommand::DeleteElementCommand(*element));
  });
  const auto status = queued.wait_for(std::chrono::milliseconds(100));
  releaseWriter.set_value();
  writer.get();
  queued.get();
  EXPECT_EQ(status, std::future_status::ready);
  EXPECT_FALSE(app.flushFrame());
  EXPECT_TRUE(app.document().document().querySelector("#target").has_value());
  EXPECT_THAT(element->cast<svg::SVGGraphicsElement>().transform(), testing::Eq(Transform2d()));
  EXPECT_FALSE(app.isDirty());
}

TEST(EditorAppTest, VisibilityAndLockTogglesBypassLockGate) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kTrivialSvg));

  auto r1 = app.document().document().querySelector("#r1");
  ASSERT_TRUE(r1.has_value());
  app.setElementLocked(*r1, true);
  ASSERT_TRUE(app.flushFrame());

  r1 = app.document().document().querySelector("#r1");
  ASSERT_TRUE(r1.has_value());
  EXPECT_EQ(r1->getAttribute(kLockedAttributeName), kLockedAttributeValue);

  app.setElementVisible(*r1, false);
  ASSERT_TRUE(app.flushFrame());
  r1 = app.document().document().querySelector("#r1");
  ASSERT_TRUE(r1.has_value());
  EXPECT_EQ(r1->getAttribute("display"), "none");

  app.setElementVisible(*r1, true);
  ASSERT_TRUE(app.flushFrame());
  r1 = app.document().document().querySelector("#r1");
  ASSERT_TRUE(r1.has_value());
  EXPECT_EQ(r1->getAttribute("display"), "inline");

  app.setElementLocked(*r1, false);
  ASSERT_TRUE(app.flushFrame());
  r1 = app.document().document().querySelector("#r1");
  ASSERT_TRUE(r1.has_value());
  EXPECT_FALSE(r1->getAttribute(kLockedAttributeName).has_value());
}

// Hiding an element with an authored non-`none` `display` value (e.g.
// `display="block"`) must not clobber it: showing again should restore the
// author's exact value rather than forcing `display="inline"`.
TEST(EditorAppTest, SetElementVisibleRestoresAuthorDisplayValueOnShow) {
  constexpr std::string_view kSvgWithBlockDisplay =
      R"(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
           <rect id="r1" x="10" y="10" width="20" height="20" fill="red" display="block"/>
         </svg>)";

  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kSvgWithBlockDisplay));

  auto r1 = app.document().document().querySelector("#r1");
  ASSERT_TRUE(r1.has_value());
  ASSERT_EQ(r1->getAttribute("display"), "block");

  app.setElementVisible(*r1, false);
  ASSERT_TRUE(app.flushFrame());
  r1 = app.document().document().querySelector("#r1");
  ASSERT_TRUE(r1.has_value());
  EXPECT_EQ(r1->getAttribute("display"), "none");

  app.setElementVisible(*r1, true);
  ASSERT_TRUE(app.flushFrame());
  r1 = app.document().document().querySelector("#r1");
  ASSERT_TRUE(r1.has_value());
  EXPECT_EQ(r1->getAttribute("display"), "block")
      << "Show should restore the author's display=block instead of forcing display=inline";
}

// When the element had no author `display` value to begin with (the common
// case), Show still falls back to writing a definitively-visible
// `display="inline"` - covered already by
// `VisibilityAndLockTogglesBypassLockGate` above. This test covers the other
// fallback: showing an element that was never hidden through this toggle
// (no captured entry at all, e.g. a fresh element or a second, redundant Show
// call) still lands on `display="inline"` rather than crashing or no-oping.
TEST(EditorAppTest, SetElementVisibleShowWithoutPriorHideWritesInline) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kTrivialSvg));

  auto r1 = app.document().document().querySelector("#r1");
  ASSERT_TRUE(r1.has_value());
  ASSERT_FALSE(r1->getAttribute("display").has_value());

  app.setElementVisible(*r1, true);
  ASSERT_TRUE(app.flushFrame());
  r1 = app.document().document().querySelector("#r1");
  ASSERT_TRUE(r1.has_value());
  EXPECT_EQ(r1->getAttribute("display"), "inline");
}

// Each hidden-display cache entry owns an `SVGElement` handle, which retains
// the document state of the element it names. Deleting a hidden element must
// therefore release its entry on the next flush; otherwise the detached
// subtree (kept in the registry for stale-reference safety) stays alive for
// the rest of the session and the cache grows across hide/delete cycles.
TEST(EditorAppTest, HiddenElementDisplayCachePrunesDeletedElement) {
  EditorApp app;

  for (int cycle = 0; cycle < 3; ++cycle) {
    ASSERT_TRUE(app.loadFromString(kTrivialSvg));
    auto r1 = app.document().document().querySelector("#r1");
    ASSERT_TRUE(r1.has_value());

    app.setElementVisible(*r1, false);
    ASSERT_TRUE(app.flushFrame());
    ASSERT_EQ(app.hiddenElementAuthorDisplayCountForTesting(), 1u) << "cycle " << cycle;

    app.applyMutation(EditorCommand::DeleteElementCommand(*r1));
    ASSERT_TRUE(app.flushFrame());

    EXPECT_FALSE(app.document().document().querySelector("#r1").has_value());
    EXPECT_EQ(app.hiddenElementAuthorDisplayCountForTesting(), 0u)
        << "hidden entry must be released when its element is deleted (cycle " << cycle << ")";
  }
}

// Deleting an ancestor detaches the hidden descendant with it, so the
// descendant's cached handle must be pruned too.
TEST(EditorAppTest, HiddenElementDisplayCachePrunesDeletedSubtree) {
  constexpr std::string_view kGroupedSvg =
      R"(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
           <g id="g1"><rect id="r1" x="10" y="10" width="20" height="20" fill="red"/></g>
         </svg>)";

  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kGroupedSvg));

  auto r1 = app.document().document().querySelector("#r1");
  auto g1 = app.document().document().querySelector("#g1");
  ASSERT_TRUE(r1.has_value());
  ASSERT_TRUE(g1.has_value());

  app.setElementVisible(*r1, false);
  ASSERT_TRUE(app.flushFrame());
  ASSERT_EQ(app.hiddenElementAuthorDisplayCountForTesting(), 1u);

  app.applyMutation(EditorCommand::DeleteElementCommand(*g1));
  ASSERT_TRUE(app.flushFrame());

  EXPECT_FALSE(app.document().document().querySelector("#g1").has_value());
  EXPECT_EQ(app.hiddenElementAuthorDisplayCountForTesting(), 0u)
      << "hidden entries in a deleted subtree must be released with it";
}

// Loading a document replaces the inner document entirely, so every cached
// handle names a dead entity space and must be dropped.
TEST(EditorAppTest, HiddenElementDisplayCacheClearsOnDocumentLoad) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kTrivialSvg));

  auto r1 = app.document().document().querySelector("#r1");
  ASSERT_TRUE(r1.has_value());
  app.setElementVisible(*r1, false);
  ASSERT_TRUE(app.flushFrame());
  ASSERT_EQ(app.hiddenElementAuthorDisplayCountForTesting(), 1u);

  ASSERT_TRUE(app.loadFromString(kTrivialSvg));
  EXPECT_EQ(app.hiddenElementAuthorDisplayCountForTesting(), 0u)
      << "a loaded document must not inherit hidden-display entries from the previous document";
}

// Source-pane reparses go through `ReplaceDocument`, which swaps in a fresh
// document like a load does. The cache must not retain handles into the
// replaced document, and Show on the reparsed element falls back to
// `display="inline"` since the pre-reparse author value is no longer known.
TEST(EditorAppTest, HiddenElementDisplayCacheClearsOnSourceReparse) {
  constexpr std::string_view kSvgWithBlockDisplay =
      R"(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
           <rect id="r1" x="10" y="10" width="20" height="20" fill="red" display="block"/>
         </svg>)";

  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kSvgWithBlockDisplay));

  auto r1 = app.document().document().querySelector("#r1");
  ASSERT_TRUE(r1.has_value());
  app.setElementVisible(*r1, false);
  ASSERT_TRUE(app.flushFrame());
  ASSERT_EQ(app.hiddenElementAuthorDisplayCountForTesting(), 1u);

  // Reparse the post-hide source: the fallback when a source-pane change
  // cannot be applied incrementally.
  app.applyMutation(
      EditorCommand::ReplaceDocumentCommand(std::string(app.document().document().source())));
  ASSERT_TRUE(app.flushFrame());
  EXPECT_EQ(app.hiddenElementAuthorDisplayCountForTesting(), 0u)
      << "a reparsed document must not inherit hidden-display entries from the previous document";

  auto reparsed = app.document().document().querySelector("#r1");
  ASSERT_TRUE(reparsed.has_value());
  EXPECT_EQ(reparsed->getAttribute("display"), "none");
  app.setElementVisible(*reparsed, true);
  ASSERT_TRUE(app.flushFrame());
  reparsed = app.document().document().querySelector("#r1");
  ASSERT_TRUE(reparsed.has_value());
  EXPECT_EQ(reparsed->getAttribute("display"), "inline")
      << "Show after a reparse has no author value to restore and must write display=inline";
}

// The default structured source-edit path deletes an element incrementally: it
// bypasses the command queue entirely (no DeleteElement, no ReplaceDocument),
// so neither `removedElements` nor a document replacement signals the detach.
// The frame version still advances, so the cache must prune on that signal or
// a hide-then-source-delete would retain the detached subtree.
TEST(EditorAppTest, HiddenElementDisplayCachePrunesStructuredSourceEditDelete) {
  constexpr std::string_view kTwoRectsSvg =
      R"(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
           <rect id="a" x="10" y="10" width="10" height="10"/>
           <rect id="b" x="50" y="50" width="10" height="10"/>
         </svg>)";

  EditorApp app;
  ASSERT_TRUE(app.structuredEditingEnabled());
  ASSERT_TRUE(app.loadFromString(kTwoRectsSvg));

  auto a = app.document().document().querySelector("#a");
  ASSERT_TRUE(a.has_value());
  app.setElementVisible(*a, false);
  ASSERT_TRUE(app.flushFrame());
  ASSERT_EQ(app.hiddenElementAuthorDisplayCountForTesting(), 1u);

  const std::string hiddenSource(app.document().document().source());
  const std::size_t start = hiddenSource.find("<rect id=\"a\"");
  ASSERT_NE(start, std::string::npos);
  const std::size_t end = hiddenSource.find("/>", start);
  ASSERT_NE(end, std::string::npos);
  std::string editedSource(hiddenSource);
  editedSource.erase(start, end + 2u - start);
  std::string previousSourceText(hiddenSource);
  std::optional<std::string> lastWritebackSourceText;

  const std::vector<SourceEditIntent> intents = {SourceEditIntent{
      .offset = start, .removedLength = end + 2u - start, .replacement = std::string()}};
  const DispatchSourceTextChangeResult dispatch = DispatchSourceEditIntents(
      app, intents, editedSource, &previousSourceText, &lastWritebackSourceText);
  ASSERT_TRUE(dispatch.dispatchedMutation);
  ASSERT_TRUE(app.document().queue().empty());

  EXPECT_FALSE(app.flushFrame())
      << "an incremental structured source edit queues no commands, so the flush applies nothing";
  EXPECT_FALSE(app.document().document().querySelector("#a").has_value());
  EXPECT_EQ(app.hiddenElementAuthorDisplayCountForTesting(), 0u)
      << "a structured source delete must release hidden entries for the deleted element";
}

// Undo/redo of a transform replays against the same live element and never
// replaces the document, so the hide/show round trip must keep working:
// Show restores the authored `display="block"` captured before the hide.
TEST(EditorAppTest, HiddenElementDisplayCacheSurvivesUndoRedoOfTransform) {
  constexpr std::string_view kSvgWithBlockDisplay =
      R"(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
           <rect id="r1" x="10" y="10" width="20" height="20" fill="red" display="block"/>
         </svg>)";

  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kSvgWithBlockDisplay));

  auto r1 = app.document().document().querySelector("#r1");
  ASSERT_TRUE(r1.has_value());
  app.setElementVisible(*r1, false);
  ASSERT_TRUE(app.flushFrame());
  ASSERT_EQ(app.hiddenElementAuthorDisplayCountForTesting(), 1u);

  const Transform2d before = r1->cast<svg::SVGGraphicsElement>().transform();
  const Transform2d after = Transform2d::Translate(Vector2d(25.0, 0.0));
  r1->cast<svg::SVGGraphicsElement>().setTransform(after);
  UndoSnapshot beforeSnapshot{
      .element = *r1, .transform = before, .writebackTarget = captureAttributeWritebackTarget(*r1)};
  UndoSnapshot afterSnapshot{
      .element = *r1, .transform = after, .writebackTarget = captureAttributeWritebackTarget(*r1)};
  app.undoTimeline().record("Drag r1", std::move(beforeSnapshot), std::move(afterSnapshot));

  app.undo();
  ASSERT_TRUE(app.flushFrame());
  auto undoneR1 = app.document().document().querySelector("#r1");
  ASSERT_TRUE(undoneR1.has_value());
  EXPECT_TRUE(undoneR1->cast<svg::SVGGraphicsElement>().transform().isIdentity());

  app.redo();
  ASSERT_TRUE(app.flushFrame());
  EXPECT_EQ(app.hiddenElementAuthorDisplayCountForTesting(), 1u)
      << "transform undo/redo must not drop or duplicate the hide/show memory";

  auto shownR1 = app.document().document().querySelector("#r1");
  ASSERT_TRUE(shownR1.has_value());
  app.setElementVisible(*shownR1, true);
  ASSERT_TRUE(app.flushFrame());
  shownR1 = app.document().document().querySelector("#r1");
  ASSERT_TRUE(shownR1.has_value());
  EXPECT_EQ(shownR1->getAttribute("display"), "block")
      << "Show after undo/redo must still restore the author's display=block";
}

TEST(EditorAppTest, SetStylePropertyOnSelectionMergesIntoStyleAttribute) {
  constexpr std::string_view kStyledSvg =
      R"(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
         <rect id="r1" x="10" y="10" width="20" height="20" fill="red"
               style="stroke: blue; opacity: 0.5"/>
       </svg>)";

  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kStyledSvg));

  auto r1 = app.document().document().querySelector("#r1");
  ASSERT_TRUE(r1.has_value());
  app.setSelection(*r1);

  ASSERT_TRUE(app.setStylePropertyOnSelection("fill", "#112233"));
  EXPECT_EQ(app.document().queue().size(), 1u);
  ASSERT_TRUE(app.flushFrame());

  auto updatedR1 = app.document().document().querySelector("#r1");
  ASSERT_TRUE(updatedR1.has_value());
  EXPECT_EQ(updatedR1->getAttribute("fill"), "red");
  EXPECT_EQ(updatedR1->getAttribute("style"), "stroke: blue; opacity: 0.5; fill: #112233");
}

TEST(EditorAppTest, SetStylePropertyOnSelectionOverridesExistingStyleProperty) {
  constexpr std::string_view kStyledSvg =
      R"(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
         <rect id="r1" x="10" y="10" width="20" height="20" fill="red"
               style="fill: blue; stroke: black"/>
       </svg>)";

  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kStyledSvg));

  auto r1 = app.document().document().querySelector("#r1");
  ASSERT_TRUE(r1.has_value());
  app.setSelection(*r1);

  ASSERT_TRUE(app.setStylePropertyOnSelection("fill", "#112233"));
  ASSERT_TRUE(app.flushFrame());

  auto updatedR1 = app.document().document().querySelector("#r1");
  ASSERT_TRUE(updatedR1.has_value());
  EXPECT_EQ(updatedR1->getAttribute("style"), "stroke: black; fill: #112233");
}

TEST(EditorAppTest, SetStylePropertyOnSelectionKeepsAuthoredPropertyNames) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(R"(<svg xmlns="http://www.w3.org/2000/svg"><rect id="r1"
      style="STROKE: black; Fill: blue; --Foo: 1"/></svg>)"));
  app.setSelection(app.document().document().querySelector("#r1").value());

  ASSERT_TRUE(app.setStylePropertyOnSelection("fill", "#112233"));
  ASSERT_TRUE(app.flushFrame());

  auto rect = app.document().document().querySelector("#r1").value();
  EXPECT_THAT(rect.getAttribute("style"),
              testing::Optional(testing::Eq("STROKE: black; --Foo: 1; Fill: #112233")));
  EXPECT_THAT(rect.getComputedStyle().fill.get(),
              testing::Optional(svg::PaintServer(
                  svg::PaintServer::Solid(css::Color(css::RGBA(0x11, 0x22, 0x33, 0xFF))))));
}

TEST(EditorAppTest, SetStylePropertyOnSelectionSkipsUnparseableDeclarations) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kTrivialSvg));

  auto r1 = app.document().document().querySelector("#r1");
  ASSERT_TRUE(r1.has_value());
  app.setSelection(*r1);

  EXPECT_FALSE(app.setStylePropertyOnSelection("", "#112233"));
  EXPECT_EQ(app.document().queue().size(), 0u);
}

TEST(EditorAppTest, RelatedStylePropertiesUseOneQueuedWriteAndPreserveOtherDeclarations) {
  EditorApp app;
  ASSERT_EQ(app.loadFromString(R"(<svg xmlns="http://www.w3.org/2000/svg"><rect id="target"
      style="opacity: 0.5; fill: red; stroke: blue"/></svg>)"),
            true);
  auto target = app.document().document().querySelector("#target");
  ASSERT_THAT(target, testing::Ne(std::nullopt));
  app.setSelection(*target);
  const std::pair<std::string_view, std::string_view> paints[] = {
      {"fill", "blue"}, {"stroke", "url(#missing) currentColor"}};
  ASSERT_EQ(app.setStylePropertiesOnSelection(paints), true);
  EXPECT_EQ(app.document().queue().size(), 1u);
  ASSERT_EQ(app.flushFrame(), true);
  EXPECT_THAT(target->getAttribute("style"),
              testing::Optional(
                  testing::Eq("opacity: 0.5; fill: blue; stroke: url(#missing) currentColor")));
}

TEST(EditorAppTest, RelatedStylePropertiesRejectInvalidBatchBeforeQueueing) {
  EditorApp app;
  ASSERT_EQ(app.loadFromString(kTrivialSvg), true);
  const std::pair<std::string_view, std::string_view> paints[] = {{"fill", "blue"},
                                                                  {"", "invalid"}};
  EXPECT_EQ(app.setStylePropertiesOnSelection(paints), false);
  auto target = app.document().document().querySelector("#r1");
  ASSERT_THAT(target, testing::Ne(std::nullopt));
  app.setSelection(*target);
  const std::string sourceBefore(app.document().document().source());
  EXPECT_EQ(app.setStylePropertiesOnSelection({}), false);
  EXPECT_EQ(app.setStylePropertiesOnSelection(paints), false);
  EXPECT_EQ(app.document().queue().size(), 0u);
  EXPECT_EQ(app.document().document().source(), sourceBefore);
}

TEST(EditorAppTest, SetStrokeWidthOnSelectionClampsNegativeValues) {
  constexpr std::string_view kStyledSvg =
      R"(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
         <rect id="r1" x="10" y="10" width="20" height="20" stroke-width="4"
               style="stroke: black; opacity: 0.5"/>
       </svg>)";

  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kStyledSvg));

  auto r1 = app.document().document().querySelector("#r1");
  ASSERT_TRUE(r1.has_value());
  app.setSelection(*r1);

  ASSERT_TRUE(app.setStrokeWidthOnSelection(-4.0));
  ASSERT_TRUE(app.flushFrame());

  auto updatedR1 = app.document().document().querySelector("#r1");
  ASSERT_TRUE(updatedR1.has_value());
  EXPECT_EQ(updatedR1->getAttribute("stroke-width"), "4");
  EXPECT_EQ(updatedR1->getAttribute("style"), "stroke: black; opacity: 0.5; stroke-width: 0");
}

TEST(EditorAppTest, SetStrokeWidthOnSelectionOverridesExistingStyleProperty) {
  constexpr std::string_view kStyledSvg =
      R"(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
         <rect id="r1" x="10" y="10" width="20" height="20" stroke-width="4"
               style="stroke-width: 9; stroke: black"/>
       </svg>)";

  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kStyledSvg));

  auto r1 = app.document().document().querySelector("#r1");
  ASSERT_TRUE(r1.has_value());
  app.setSelection(*r1);

  ASSERT_TRUE(app.setStrokeWidthOnSelection(2.5));
  ASSERT_TRUE(app.flushFrame());

  auto updatedR1 = app.document().document().querySelector("#r1");
  ASSERT_TRUE(updatedR1.has_value());
  EXPECT_EQ(updatedR1->getAttribute("stroke-width"), "4");
  EXPECT_EQ(updatedR1->getAttribute("style"), "stroke: black; stroke-width: 2.5");
}

TEST(EditorAppTest, SetActiveStrokeWidthClampsNegativeValues) {
  EditorApp app;

  app.setActiveStrokeWidth(-4.0);

  EXPECT_EQ(app.activePaintStyle().strokeWidth, Lengthd(0.0));
}

TEST(EditorAppTest, SetActiveStrokeWidthFromTextReadsTheLeadingNumber) {
  EditorApp app;

  EXPECT_TRUE(app.setActiveStrokeWidthFromText("2.5px"));
  EXPECT_EQ(app.activePaintStyle().strokeWidth, Lengthd(2.5));
  EXPECT_FALSE(app.setActiveStrokeWidthFromText("wide"));
  EXPECT_EQ(app.activePaintStyle().strokeWidth, Lengthd(2.5));
}

// Style values from replayed actions and the editor-control tool can carry whitespace before the
// number, which CSS ignores, so the active width must follow the value the selection receives.
TEST(EditorAppTest, SetActiveStrokeWidthFromTextSkipsLeadingWhitespace) {
  EditorApp app;

  EXPECT_TRUE(app.setActiveStrokeWidthFromText(" 2.5px"));
  EXPECT_EQ(app.activePaintStyle().strokeWidth, Lengthd(2.5));
  EXPECT_TRUE(app.setActiveStrokeWidthFromText("\t\n\f\r 3"));
  EXPECT_EQ(app.activePaintStyle().strokeWidth, Lengthd(3.0));
  EXPECT_FALSE(app.setActiveStrokeWidthFromText(" \t"));
  EXPECT_EQ(app.activePaintStyle().strokeWidth, Lengthd(3.0));
}

// Only a CSS number sets the width, so non-finite words leave it unchanged instead of producing an
// infinite or undefined stroke.
TEST(EditorAppTest, SetActiveStrokeWidthFromTextRejectsNonFiniteWords) {
  EditorApp app;
  ASSERT_TRUE(app.setActiveStrokeWidthFromText("2"));

  EXPECT_FALSE(app.setActiveStrokeWidthFromText("inf"));
  EXPECT_FALSE(app.setActiveStrokeWidthFromText(" nan"));
  EXPECT_EQ(app.activePaintStyle().strokeWidth, Lengthd(2.0));
}

// Replayed stroke widths read with the locale-independent parser, so a comma-decimal C locale does
// not truncate "2.5" to 2.
TEST(EditorAppTest, SetActiveStrokeWidthFromTextIgnoresACommaDecimalCLocale) {
  const ScopedCommaDecimalNumericLocale locale;
  if (!locale.applied()) {
    GTEST_SKIP() << "No comma-decimal locale is installed";
  }
  EditorApp app;

  EXPECT_TRUE(app.setActiveStrokeWidthFromText("2.5"));
  EXPECT_EQ(app.activePaintStyle().strokeWidth, Lengthd(2.5));
}

TEST(EditorAppTest, PathOperationAvailabilityReportsNoDocument) {
  EditorApp app;

  const PathOperationAvailability availability =
      app.pathOperationAvailability(PathOperationKind::Union);

  EXPECT_FALSE(availability.canApply);
  EXPECT_EQ(availability.reason, "No SVG document is loaded");
  EXPECT_FALSE(app.applyPathOperation(PathOperationKind::Union));
}

TEST(EditorAppTest, PathOperationAvailabilityRequiresMultipleGeometryElements) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kTrivialSvg));

  EXPECT_FALSE(app.pathOperationAvailability(PathOperationKind::Union).canApply);

  auto r1 = app.document().document().querySelector("#r1");
  auto r2 = app.document().document().querySelector("#r2");
  ASSERT_TRUE(r1.has_value());
  ASSERT_TRUE(r2.has_value());

  app.setSelection(*r1);
  EXPECT_FALSE(app.pathOperationAvailability(PathOperationKind::Union).canApply);

  app.setSelection(std::vector<svg::SVGElement>{*r1, *r2});
  EXPECT_TRUE(app.pathOperationAvailability(PathOperationKind::Union).canApply);
  EXPECT_TRUE(app.pathOperationAvailability(PathOperationKind::SubtractFront).canApply);
}

TEST(EditorAppTest, PathOperationAvailabilityRejectsUnsupportedSelectionMembers) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kTrivialSvg));

  auto r1 = app.document().document().querySelector("#r1");
  ASSERT_TRUE(r1.has_value());
  app.setSelection(std::vector<svg::SVGElement>{app.document().document().svgElement(), *r1});

  const PathOperationAvailability availability =
      app.pathOperationAvailability(PathOperationKind::Union);
  EXPECT_FALSE(availability.canApply);
  EXPECT_EQ(availability.reason, "Selection includes unsupported or empty geometry");
}

TEST(EditorAppTest, PathOperationAvailabilityRejectsDetachedSelectionMembers) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kTrivialSvg));

  svg::SVGPathElement detachedPath = svg::SVGPathElement::Create(app.document().document());
  detachedPath.setAttribute("d", "M 0 0 L 10 0 L 10 10 Z");

  auto r1 = app.document().document().querySelector("#r1");
  ASSERT_TRUE(r1.has_value());
  app.setSelection(std::vector<svg::SVGElement>{detachedPath, *r1});

  const PathOperationAvailability availability =
      app.pathOperationAvailability(PathOperationKind::Union);
  EXPECT_FALSE(availability.canApply);
  EXPECT_EQ(availability.reason, "Selection includes detached geometry");
  EXPECT_FALSE(app.applyPathOperation(PathOperationKind::Union));
}

TEST(EditorAppTest, PathOperationAvailabilityUnderConcurrentDomHoldsAccess) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kTrivialSvg));

  auto r1 = app.document().document().querySelector("#r1");
  auto r2 = app.document().document().querySelector("#r2");
  ASSERT_TRUE(r1.has_value());
  ASSERT_TRUE(r2.has_value());
  app.setSelection(std::vector<svg::SVGElement>{*r1, *r2});

  app.document().document().setThreadingMode(svg::ThreadingMode::ConcurrentDom);

  const PathOperationAvailability availability =
      app.pathOperationAvailability(PathOperationKind::Union);

  EXPECT_TRUE(availability.canApply) << availability.reason;
}

TEST(EditorAppTest, PathOperationUnavailableWhileDocumentMutationIsPending) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kTrivialSvg));

  auto r1 = app.document().document().querySelector("#r1");
  auto r2 = app.document().document().querySelector("#r2");
  ASSERT_TRUE(r1.has_value());
  ASSERT_TRUE(r2.has_value());
  app.setSelection(std::vector<svg::SVGElement>{*r1, *r2});

  app.applyMutation(EditorCommand::SetAttributeCommand(*r1, "fill", "green"));

  const PathOperationAvailability availability =
      app.pathOperationAvailability(PathOperationKind::Union);
  EXPECT_FALSE(availability.canApply);
  EXPECT_FALSE(app.applyPathOperation(PathOperationKind::Union));
}

TEST(EditorAppTest, CompoundPathUnbundleAvailabilityReportsNoDocument) {
  EditorApp app;

  const PathOperationAvailability availability = app.compoundPathUnbundleAvailability();

  EXPECT_FALSE(availability.canApply);
  EXPECT_EQ(availability.reason, "No SVG document is loaded");
  EXPECT_FALSE(app.unbundleCompoundPath());
}

TEST(EditorAppTest, CompoundPathUnbundleAvailabilityRequiresMultipleContours) {
  constexpr std::string_view kCompoundSvg =
      R"(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
         <path id="single" d="M 0 0 L 10 0 L 10 10 L 0 10 Z"/>
         <path id="compound"
               d="M 20 0 L 30 0 L 30 10 L 20 10 Z
                  M 40 0 L 50 0 L 50 10 L 40 10 Z"/>
         <path id="donut" fill-rule="evenodd"
               d="M 0 20 L 40 20 L 40 60 L 0 60 Z
                  M 10 30 L 30 30 L 30 50 L 10 50 Z"/>
       </svg>)";

  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kCompoundSvg));

  auto single = app.document().document().querySelector("#single");
  auto compound = app.document().document().querySelector("#compound");
  auto donut = app.document().document().querySelector("#donut");
  ASSERT_TRUE(single.has_value());
  ASSERT_TRUE(compound.has_value());
  ASSERT_TRUE(donut.has_value());

  app.setSelection(*single);
  EXPECT_FALSE(app.compoundPathUnbundleAvailability().canApply);

  app.setSelection(*donut);
  EXPECT_TRUE(app.compoundPathUnbundleAvailability().canApply);

  app.setSelection(*compound);
  EXPECT_TRUE(app.compoundPathUnbundleAvailability().canApply);
}

TEST(EditorAppTest, CompoundPathUnbundleAvailabilityRejectsUnsupportedTargets) {
  constexpr std::string_view kUnsupportedSvg =
      R"(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
         <rect id="rect" x="10" y="10" width="20" height="20" fill="red"/>
         <path id="empty" d=""/>
       </svg>)";

  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kUnsupportedSvg));

  auto rect = app.document().document().querySelector("#rect");
  auto empty = app.document().document().querySelector("#empty");
  ASSERT_TRUE(rect.has_value());
  ASSERT_TRUE(empty.has_value());

  app.setSelection(*rect);
  PathOperationAvailability availability = app.compoundPathUnbundleAvailability();
  EXPECT_FALSE(availability.canApply);
  EXPECT_EQ(availability.reason, "Target is not a path");

  app.setSelection(*empty);
  availability = app.compoundPathUnbundleAvailability();
  EXPECT_FALSE(availability.canApply);
  EXPECT_EQ(availability.reason, "Path has no geometry");

  svg::SVGPathElement detachedPath = svg::SVGPathElement::Create(app.document().document());
  detachedPath.setAttribute("d", "M 20 20 L 30 20 L 30 30 Z M 40 40 L 50 40 L 50 50 Z");
  availability = app.compoundPathUnbundleAvailability(detachedPath);
  EXPECT_FALSE(availability.canApply);
  EXPECT_EQ(availability.reason, "Target path is detached");
}

TEST(EditorAppTest, UnbundleCompoundPathReplacesExplicitTargetAndRestoresUndoSelection) {
  constexpr std::string_view kCompoundSvg =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
         <path id="compound" fill="red" stroke="black" transform="translate(2 3)"
               d="M 10 10 L 30 10 L 30 30 L 10 30 Z
                  M 50 50 L 70 50 L 70 70 L 50 70 Z"/>
       </svg>)svg";

  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kCompoundSvg));

  auto compound = app.document().document().querySelector("#compound");
  ASSERT_TRUE(compound.has_value());
  EXPECT_TRUE(app.compoundPathUnbundleAvailability(*compound).canApply);

  ASSERT_TRUE(app.unbundleCompoundPath(*compound));
  ASSERT_EQ(app.selectedElements().size(), 2u);
  for (const svg::SVGElement& selected : app.selectedElements()) {
    ASSERT_TRUE(selected.isa<svg::SVGPathElement>());
    EXPECT_FALSE(selected.getAttribute("id").has_value());
    EXPECT_EQ(selected.getAttribute("fill"), "red");
    EXPECT_EQ(selected.getAttribute("stroke"), "black");
    EXPECT_EQ(selected.getAttribute("transform"), "translate(2 3)");
  }

  ASSERT_TRUE(app.flushFrame());
  EXPECT_EQ(app.undoTimeline().entryCount(), 1u);
  ASSERT_TRUE(app.undoTimeline().nextUndoLabel().has_value());
  EXPECT_EQ(*app.undoTimeline().nextUndoLabel(), "Unbundle compound path");
  EXPECT_FALSE(app.document().document().querySelector("#compound").has_value());

  const std::vector<svg::SVGPathElement> paths = RootPathChildren(app);
  EXPECT_THAT(PathData(paths), ::testing::ElementsAre("M 10 10 L 30 10 L 30 30 L 10 30 Z",
                                                      "M 50 50 L 70 50 L 70 70 L 50 70 Z"));
  EXPECT_NE(app.document().document().source().find("M 10 10 L 30 10"), std::string_view::npos);
  EXPECT_EQ(app.document().document().source().find(R"(id="compound")"), std::string_view::npos);

  app.undo();
  ASSERT_TRUE(app.flushFrame());
  EXPECT_TRUE(app.document().document().querySelector("#compound").has_value());
  EXPECT_EQ(RootPathChildren(app).size(), 1u);
  EXPECT_THAT(ElementIds(app.selectedElements()), ::testing::ElementsAre("compound"));
}

TEST(EditorAppTest, UnbundleCompoundPathReleasesNestedHoleContours) {
  constexpr std::string_view kCompoundDonutsSvg =
      R"(<svg xmlns="http://www.w3.org/2000/svg" width="120" height="80">
         <path id="compound" fill-rule="evenodd" fill="red"
               d="M 0 0 L 40 0 L 40 40 L 0 40 Z
                  M 10 10 L 30 10 L 30 30 L 10 30 Z
                  M 60 0 L 100 0 L 100 40 L 60 40 Z
                  M 70 10 L 90 10 L 90 30 L 70 30 Z"/>
       </svg>)";

  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kCompoundDonutsSvg));

  auto compound = app.document().document().querySelector("#compound");
  ASSERT_TRUE(compound.has_value());
  app.setSelection(*compound);

  ASSERT_TRUE(app.unbundleCompoundPath());
  ASSERT_TRUE(app.flushFrame());

  const std::vector<svg::SVGPathElement> paths = RootPathChildren(app);
  for (const svg::SVGPathElement& path : paths) {
    EXPECT_EQ(path.getAttribute("fill-rule"), "evenodd");
  }
  EXPECT_THAT(PathData(paths), ::testing::ElementsAre("M 0 0 L 40 0 L 40 40 L 0 40 Z",
                                                      "M 10 10 L 30 10 L 30 30 L 10 30 Z",
                                                      "M 60 0 L 100 0 L 100 40 L 60 40 Z",
                                                      "M 70 10 L 90 10 L 90 30 L 70 30 Z"));
}

TEST(EditorAppTest, UnbundleCompoundPathSupportsDonnerDWithCounter) {
  const donner::tests::RequiredRunfile splash =
      donner::tests::ReadRequiredRunfile("donner_splash.svg");
  DONNER_REQUIRE_RUNFILE(splash);

  EditorApp app;
  ASSERT_TRUE(app.loadFromString(splash.contents));

  auto donnerD = app.document().document().querySelector("#Donner_D");
  ASSERT_TRUE(donnerD.has_value());
  ASSERT_TRUE(donnerD->isa<svg::SVGPathElement>());
  EXPECT_TRUE(app.compoundPathUnbundleAvailability(*donnerD).canApply);

  ASSERT_TRUE(app.unbundleCompoundPath(*donnerD));
  EXPECT_THAT(AttributeValues(app.selectedElements(), "class"),
              ::testing::ElementsAre(std::optional<std::string>("cls-5"),
                                     std::optional<std::string>("cls-5")));
  EXPECT_THAT(AttributeValues(app.selectedElements(), "id"),
              ::testing::ElementsAre(std::nullopt, std::nullopt));

  ASSERT_TRUE(app.flushFrame());
  EXPECT_FALSE(app.document().document().querySelector("#Donner_D").has_value());
  EXPECT_THAT(SelectedPathData(app), ::testing::ElementsAre(::testing::HasSubstr("M 302.82"),
                                                            ::testing::HasSubstr("M 312.81")));
}

TEST(EditorAppTest, PathUnionReplacesSelectionWithBooleanPath) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kTrivialSvg));

  auto r1 = app.document().document().querySelector("#r1");
  auto r2 = app.document().document().querySelector("#r2");
  ASSERT_TRUE(r1.has_value());
  ASSERT_TRUE(r2.has_value());
  app.setSelection(std::vector<svg::SVGElement>{*r1, *r2});

  ASSERT_TRUE(app.applyPathOperation(PathOperationKind::Union));
  ASSERT_EQ(app.selectedElements().size(), 1u);
  ASSERT_TRUE(app.selectedElements().front().isa<svg::SVGPathElement>());
  EXPECT_EQ(std::string_view(app.selectedElements().front().cast<svg::SVGPathElement>().d()),
            "M 10 10 L 30 10 L 30 30 L 10 30 Z M 50 50 L 70 50 L 70 70 L 50 70 Z");

  ASSERT_TRUE(app.flushFrame());
  EXPECT_FALSE(app.document().document().querySelector("#r1").has_value());
  EXPECT_FALSE(app.document().document().querySelector("#r2").has_value());
  auto result = app.document().document().querySelector("path");
  ASSERT_TRUE(result.has_value());
  ASSERT_TRUE(result->isa<svg::SVGPathElement>());
  EXPECT_EQ(std::string_view(result->cast<svg::SVGPathElement>().d()),
            "M 10 10 L 30 10 L 30 30 L 10 30 Z M 50 50 L 70 50 L 70 70 L 50 70 Z");
  EXPECT_NE(app.document().document().source().find(R"(<path d="M 10 10 L 30 10)"),
            std::string_view::npos);
}

TEST(EditorAppTest, PathOperationOnEqualPathsKeepsTheirPathData) {
  for (const PathOperationKind operation :
       {PathOperationKind::Union, PathOperationKind::Intersect}) {
    for (const std::string d :
         {"M 50 50 L 150 50 L 150 150 Z L 50 150", "M 50 50 L 150 50 L 150 150 Z Z",
          "M 50 50 L 150 50 L 150 150 Z M 50 50 L 50 150", "M 50 50 L 150 50 L 150 150 Z"}) {
      SCOPED_TRACE(d);
      EditorApp app;
      // The transform makes the operation map the points to the document and back.
      const std::string paths = R"(<path id="a" d=")" + d + R"("/><path id="b" d=")" + d + R"("/>)";
      ASSERT_THAT(app.loadFromString(R"svg(<svg xmlns="http://www.w3.org/2000/svg">)svg"
                                     R"svg(<g transform="translate(10 20)">)svg" +
                                     paths + "</g></svg>"),
                  ::testing::IsTrue());
      app.setSelection(
          std::vector<svg::SVGElement>{*app.document().document().querySelector("#a"),
                                       *app.document().document().querySelector("#b")});
      ASSERT_THAT(app.applyPathOperation(operation), ::testing::IsTrue());
      ASSERT_THAT(app.selectedElements(), ::testing::SizeIs(1));
      EXPECT_THAT(std::string(app.selectedElements().front().cast<svg::SVGPathElement>().d()),
                  ::testing::Eq(d));
    }
  }
}

TEST(EditorAppTest, PathOperationRecordsStructuralUndo) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kTrivialSvg));

  auto r1 = app.document().document().querySelector("#r1");
  auto r2 = app.document().document().querySelector("#r2");
  ASSERT_TRUE(r1.has_value());
  ASSERT_TRUE(r2.has_value());
  app.setSelection(std::vector<svg::SVGElement>{*r1, *r2});

  ASSERT_TRUE(app.applyPathOperation(PathOperationKind::Union));
  ASSERT_TRUE(app.flushFrame());
  ASSERT_EQ(app.undoTimeline().entryCount(), 1u);
  ASSERT_TRUE(app.undoTimeline().nextUndoLabel().has_value());
  EXPECT_EQ(*app.undoTimeline().nextUndoLabel(), "Path operation");
  EXPECT_FALSE(app.document().document().querySelector("#r1").has_value());
  EXPECT_TRUE(app.document().document().querySelector("path").has_value());

  app.undo();
  ASSERT_TRUE(app.flushFrame());
  EXPECT_TRUE(app.document().document().querySelector("#r1").has_value());
  EXPECT_TRUE(app.document().document().querySelector("#r2").has_value());
  EXPECT_FALSE(app.document().document().querySelector("path").has_value());
  EXPECT_THAT(ElementIds(app.selectedElements()), ::testing::ElementsAre("r1", "r2"));
  EXPECT_TRUE(app.canRedo());

  app.redo();
  ASSERT_TRUE(app.flushFrame());
  EXPECT_FALSE(app.document().document().querySelector("#r1").has_value());
  EXPECT_FALSE(app.document().document().querySelector("#r2").has_value());
  EXPECT_TRUE(app.document().document().querySelector("path").has_value());
  EXPECT_THAT(SelectedPathData(app),
              ::testing::ElementsAre(::testing::HasSubstr("M 10 10 L 30 10")));
}

TEST(EditorAppTest, PathIntersectReplacesSelectionWithOverlapPath) {
  constexpr std::string_view kOverlappingSvg =
      R"(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
         <rect id="r1" x="10" y="10" width="40" height="40" fill="red"/>
         <rect id="r2" x="30" y="25" width="40" height="20" fill="blue"/>
       </svg>)";
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kOverlappingSvg));

  auto r1 = app.document().document().querySelector("#r1");
  auto r2 = app.document().document().querySelector("#r2");
  ASSERT_TRUE(r1.has_value());
  ASSERT_TRUE(r2.has_value());
  app.setSelection(std::vector<svg::SVGElement>{*r1, *r2});

  ASSERT_TRUE(app.applyPathOperation(PathOperationKind::Intersect));
  ASSERT_TRUE(app.flushFrame());

  auto result = app.document().document().querySelector("path");
  ASSERT_TRUE(result.has_value());
  ASSERT_TRUE(result->isa<svg::SVGPathElement>());
  EXPECT_EQ(std::string_view(result->cast<svg::SVGPathElement>().d()),
            "M 30 25 L 50 25 L 50 45 L 30 45 Z");
}

TEST(EditorAppTest, PathIntersectUnavailableWhenBoundsDoNotOverlap) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kTrivialSvg));

  auto r1 = app.document().document().querySelector("#r1");
  auto r2 = app.document().document().querySelector("#r2");
  ASSERT_TRUE(r1.has_value());
  ASSERT_TRUE(r2.has_value());
  app.setSelection(std::vector<svg::SVGElement>{*r1, *r2});

  const std::string sourceBefore(app.document().document().source());
  EXPECT_FALSE(app.pathOperationAvailability(PathOperationKind::Intersect).canApply);
  EXPECT_FALSE(app.applyPathOperation(PathOperationKind::Intersect));
  EXPECT_EQ(app.document().document().source(), sourceBefore);
  EXPECT_EQ(app.document().queue().size(), 0u);
  EXPECT_EQ(app.selectedElements().size(), 2u);
  EXPECT_EQ(app.undoTimeline().entryCount(), 0u);
}

TEST(EditorAppTest, EmptyPathIntersectLeavesDocumentUnchanged) {
  constexpr std::string_view kHoleSvg =
      R"(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
         <path id="donut" fill-rule="evenodd"
               d="M 0 0 L 100 0 L 100 100 L 0 100 Z
                  M 25 25 L 75 25 L 75 75 L 25 75 Z"/>
         <rect id="inside-hole" x="40" y="40" width="10" height="10" fill="blue"/>
       </svg>)";
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kHoleSvg));

  auto donut = app.document().document().querySelector("#donut");
  auto insideHole = app.document().document().querySelector("#inside-hole");
  ASSERT_TRUE(donut.has_value());
  ASSERT_TRUE(insideHole.has_value());
  app.setSelection(std::vector<svg::SVGElement>{*donut, *insideHole});

  const std::string sourceBefore(app.document().document().source());
  EXPECT_TRUE(app.pathOperationAvailability(PathOperationKind::Intersect).canApply);
  EXPECT_FALSE(app.applyPathOperation(PathOperationKind::Intersect));
  EXPECT_EQ(app.document().document().source(), sourceBefore);
  EXPECT_EQ(app.document().queue().size(), 0u);
  EXPECT_EQ(app.selectedElements().size(), 2u);
  EXPECT_EQ(app.undoTimeline().entryCount(), 0u);
}

TEST(EditorAppTest, PathSubtractFrontReplacesSelectionWithDifferencePath) {
  constexpr std::string_view kOverlappingSvg =
      R"(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
         <rect id="r1" x="10" y="10" width="40" height="40" fill="red"/>
         <rect id="r2" x="30" y="25" width="40" height="20" fill="blue"/>
       </svg>)";
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kOverlappingSvg));

  auto r1 = app.document().document().querySelector("#r1");
  auto r2 = app.document().document().querySelector("#r2");
  ASSERT_TRUE(r1.has_value());
  ASSERT_TRUE(r2.has_value());
  app.setSelection(std::vector<svg::SVGElement>{*r1, *r2});

  ASSERT_TRUE(app.applyPathOperation(PathOperationKind::SubtractFront));
  ASSERT_TRUE(app.flushFrame());

  auto result = app.document().document().querySelector("path");
  ASSERT_TRUE(result.has_value());
  ASSERT_TRUE(result->isa<svg::SVGPathElement>());
  const svg::SVGPathElement resultPath = result->cast<svg::SVGPathElement>();
  const std::optional<Path> spline = resultPath.computedSpline();
  ASSERT_TRUE(spline.has_value());
  EXPECT_TRUE(spline->isInside({20, 20}));
  EXPECT_FALSE(spline->isInside({35, 30}));
}

TEST(EditorAppTest, PathSubtractFrontUsesSvgPaintOrderWhenSelectionIsReversed) {
  constexpr std::string_view kOverlappingSvg =
      R"(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
         <rect id="back" x="10" y="10" width="40" height="40" fill="red"/>
         <rect id="front" x="30" y="25" width="40" height="20" fill="blue"/>
       </svg>)";
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kOverlappingSvg));

  auto back = app.document().document().querySelector("#back");
  auto front = app.document().document().querySelector("#front");
  ASSERT_TRUE(back.has_value());
  ASSERT_TRUE(front.has_value());
  app.setSelection(std::vector<svg::SVGElement>{*front, *back});

  ASSERT_TRUE(app.applyPathOperation(PathOperationKind::SubtractFront));
  ASSERT_TRUE(app.flushFrame());

  auto result = app.document().document().querySelector("path");
  ASSERT_TRUE(result.has_value());
  EXPECT_EQ(result->getAttribute("fill"), "red");
  const std::optional<Path> spline = result->cast<svg::SVGPathElement>().computedSpline();
  ASSERT_TRUE(spline.has_value());
  EXPECT_TRUE(spline->isInside({20, 20}));
  EXPECT_FALSE(spline->isInside({35, 30}));
  EXPECT_FALSE(spline->isInside({60, 30}));
}

TEST(EditorAppTest, PathSubtractBackUsesFrontmostElementAsBase) {
  constexpr std::string_view kOverlappingSvg =
      R"(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
         <rect id="back" x="10" y="10" width="40" height="40" fill="red"/>
         <rect id="front" x="30" y="25" width="40" height="20" fill="blue"/>
       </svg>)";
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kOverlappingSvg));

  auto back = app.document().document().querySelector("#back");
  auto front = app.document().document().querySelector("#front");
  ASSERT_TRUE(back.has_value());
  ASSERT_TRUE(front.has_value());
  app.setSelection(std::vector<svg::SVGElement>{*back, *front});

  ASSERT_TRUE(app.applyPathOperation(PathOperationKind::SubtractBack));
  ASSERT_TRUE(app.flushFrame());

  auto result = app.document().document().querySelector("path");
  ASSERT_TRUE(result.has_value());
  ASSERT_TRUE(result->isa<svg::SVGPathElement>());
  EXPECT_EQ(result->getAttribute("fill"), "blue");
  const svg::SVGPathElement resultPath = result->cast<svg::SVGPathElement>();
  const std::optional<Path> spline = resultPath.computedSpline();
  ASSERT_TRUE(spline.has_value());
  EXPECT_FALSE(spline->isInside({35, 30}));
  EXPECT_TRUE(spline->isInside({60, 30}));
}

TEST(EditorAppTest, PathSubtractBackUsesSvgPaintOrderWhenSelectionIsReversed) {
  constexpr std::string_view kOverlappingSvg =
      R"(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
         <rect id="back" x="10" y="10" width="40" height="40" fill="red"/>
         <rect id="front" x="30" y="25" width="40" height="20" fill="blue"/>
       </svg>)";
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kOverlappingSvg));

  auto back = app.document().document().querySelector("#back");
  auto front = app.document().document().querySelector("#front");
  ASSERT_TRUE(back.has_value());
  ASSERT_TRUE(front.has_value());
  app.setSelection(std::vector<svg::SVGElement>{*front, *back});

  ASSERT_TRUE(app.applyPathOperation(PathOperationKind::SubtractBack));
  ASSERT_TRUE(app.flushFrame());

  auto result = app.document().document().querySelector("path");
  ASSERT_TRUE(result.has_value());
  EXPECT_EQ(result->getAttribute("fill"), "blue");
  const std::optional<Path> spline = result->cast<svg::SVGPathElement>().computedSpline();
  ASSERT_TRUE(spline.has_value());
  EXPECT_FALSE(spline->isInside({20, 20}));
  EXPECT_FALSE(spline->isInside({35, 30}));
  EXPECT_TRUE(spline->isInside({60, 30}));
}

TEST(EditorAppTest, PathExcludeReplacesSelectionWithXorPath) {
  constexpr std::string_view kOverlappingSvg =
      R"(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
         <rect id="r1" x="10" y="10" width="40" height="40" fill="red"/>
         <rect id="r2" x="30" y="25" width="40" height="20" fill="blue"/>
       </svg>)";
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kOverlappingSvg));

  auto r1 = app.document().document().querySelector("#r1");
  auto r2 = app.document().document().querySelector("#r2");
  ASSERT_TRUE(r1.has_value());
  ASSERT_TRUE(r2.has_value());
  app.setSelection(std::vector<svg::SVGElement>{*r1, *r2});

  ASSERT_TRUE(app.applyPathOperation(PathOperationKind::Exclude));
  ASSERT_TRUE(app.flushFrame());

  auto result = app.document().document().querySelector("path");
  ASSERT_TRUE(result.has_value());
  ASSERT_TRUE(result->isa<svg::SVGPathElement>());
  const svg::SVGPathElement resultPath = result->cast<svg::SVGPathElement>();
  const std::optional<Path> spline = resultPath.computedSpline();
  ASSERT_TRUE(spline.has_value());
  EXPECT_TRUE(spline->isInside({20, 20}));
  EXPECT_FALSE(spline->isInside({35, 30}));
  EXPECT_TRUE(spline->isInside({60, 30}));
}

TEST(EditorAppTest, PathOperationAppliesElementTransformsInDocumentSpace) {
  constexpr std::string_view kTransformedSvg =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
         <rect id="moved" x="0" y="0" width="30" height="30" fill="red"
               transform="translate(20 10)"/>
         <rect id="fixed" x="30" y="20" width="30" height="30" fill="blue"/>
       </svg>)svg";
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kTransformedSvg));

  auto moved = app.document().document().querySelector("#moved");
  auto fixed = app.document().document().querySelector("#fixed");
  ASSERT_TRUE(moved.has_value());
  ASSERT_TRUE(fixed.has_value());
  app.setSelection(std::vector<svg::SVGElement>{*moved, *fixed});

  ASSERT_TRUE(app.applyPathOperation(PathOperationKind::Intersect));
  ASSERT_TRUE(app.flushFrame());

  auto result = app.document().document().querySelector("path");
  ASSERT_TRUE(result.has_value());
  ASSERT_TRUE(result->isa<svg::SVGPathElement>());
  const svg::SVGPathElement resultPath = result->cast<svg::SVGPathElement>();
  const std::optional<Path> spline = resultPath.computedSpline();
  ASSERT_TRUE(spline.has_value());
  EXPECT_TRUE(spline->isInside({35, 25}));
  EXPECT_FALSE(spline->isInside({15, 15}));
  EXPECT_FALSE(spline->isInside({55, 45}));
}

TEST(EditorAppTest, PathIntersectUsesBezierGeometryNotAabb) {
  constexpr std::string_view kCurvedSvg =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
         <circle id="left" cx="40" cy="50" r="25" fill="red"/>
         <circle id="right" cx="60" cy="50" r="25" fill="blue"/>
       </svg>)svg";
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kCurvedSvg));

  auto left = app.document().document().querySelector("#left");
  auto right = app.document().document().querySelector("#right");
  ASSERT_TRUE(left.has_value());
  ASSERT_TRUE(right.has_value());
  app.setSelection(std::vector<svg::SVGElement>{*left, *right});

  ASSERT_TRUE(app.applyPathOperation(PathOperationKind::Intersect));
  ASSERT_TRUE(app.flushFrame());

  auto result = app.document().document().querySelector("path");
  ASSERT_TRUE(result.has_value());
  ASSERT_TRUE(result->isa<svg::SVGPathElement>());
  const svg::SVGPathElement resultPath = result->cast<svg::SVGPathElement>();
  const std::optional<Path> spline = resultPath.computedSpline();
  ASSERT_TRUE(spline.has_value());
  EXPECT_TRUE(HasCommand(*spline, Path::Verb::CurveTo));
  EXPECT_TRUE(spline->isInside({50, 50}));
  EXPECT_FALSE(spline->isInside({25, 50}));
  EXPECT_FALSE(spline->isInside({75, 50}));
  ExpectBoxInside(spline->bounds(), Box2d::FromXYWH(15.0, 25.0, 70.0, 50.0), 0.01);
  EXPECT_LE(spline->commands().size(), 12u);
}

TEST(EditorAppTest, PathOperationConvertsDocumentResultToTransformedParentSpace) {
  constexpr std::string_view kGroupedSvg =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
         <g id="layer" transform="translate(20 10)">
           <rect id="back" x="0" y="0" width="30" height="30" fill="red"/>
           <rect id="front" x="10" y="10" width="30" height="30" fill="blue"/>
         </g>
       </svg>)svg";
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kGroupedSvg));

  auto back = app.document().document().querySelector("#back");
  auto front = app.document().document().querySelector("#front");
  ASSERT_TRUE(back.has_value());
  ASSERT_TRUE(front.has_value());
  app.setSelection(std::vector<svg::SVGElement>{*back, *front});

  ASSERT_TRUE(app.applyPathOperation(PathOperationKind::Intersect));
  ASSERT_TRUE(app.flushFrame());

  auto result = app.document().document().querySelector("path");
  ASSERT_TRUE(result.has_value());
  ASSERT_TRUE(result->isa<svg::SVGPathElement>());
  ASSERT_TRUE(result->parentElement().has_value());
  EXPECT_EQ(result->parentElement()->id(), "layer");

  const svg::SVGPathElement resultPath = result->cast<svg::SVGPathElement>();
  const std::optional<Path> spline = resultPath.computedSpline();
  ASSERT_TRUE(spline.has_value());
  EXPECT_TRUE(spline->isInside({15, 15}));
  EXPECT_FALSE(spline->isInside({35, 25}));

  const std::string source(app.document().document().source());
  const std::size_t groupOpen = source.find(R"(<g id="layer")");
  const std::size_t pathOffset = source.find("<path");
  const std::size_t groupClose = source.find("</g>");
  ASSERT_NE(groupOpen, std::string::npos) << source;
  ASSERT_NE(pathOffset, std::string::npos) << source;
  ASSERT_NE(groupClose, std::string::npos) << source;
  EXPECT_LT(groupOpen, pathOffset) << source;
  EXPECT_LT(pathOffset, groupClose) << source;
  EXPECT_EQ(source.find("<rect"), std::string::npos) << source;
}

TEST(EditorAppTest, PathOperationConvertsDocumentResultThroughRootViewBox) {
  constexpr std::string_view kViewBoxSvg =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100"
                 viewBox="0 0 50 50">
         <rect id="back" x="0" y="0" width="30" height="30" fill="red"/>
         <rect id="front" x="10" y="10" width="30" height="30" fill="blue"/>
       </svg>)svg";
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kViewBoxSvg));

  auto back = app.document().document().querySelector("#back");
  auto front = app.document().document().querySelector("#front");
  ASSERT_TRUE(back.has_value());
  ASSERT_TRUE(front.has_value());
  app.setSelection(std::vector<svg::SVGElement>{*back, *front});

  ASSERT_TRUE(app.applyPathOperation(PathOperationKind::Intersect));
  ASSERT_TRUE(app.flushFrame());

  auto result = app.document().document().querySelector("path");
  ASSERT_TRUE(result.has_value());
  ASSERT_TRUE(result->isa<svg::SVGPathElement>());

  const svg::SVGPathElement resultPath = result->cast<svg::SVGPathElement>();
  const std::optional<Path> spline = resultPath.computedSpline();
  ASSERT_TRUE(spline.has_value());
  EXPECT_TRUE(spline->isInside({15, 15}));
  EXPECT_FALSE(spline->isInside({35, 25}));
}

TEST(EditorAppTest, HitTestFindsDonnerLetterAtSolidStem) {
  const donner::tests::RequiredRunfile splashSource =
      donner::tests::ReadRequiredRunfile("donner_splash.svg");
  DONNER_REQUIRE_RUNFILE(splashSource);

  EditorApp app;
  ASSERT_TRUE(app.loadFromString(splashSource.contents));

  const std::optional<svg::SVGGraphicsElement> hit = app.hitTest(Vector2d(281.0, 395.0));
  ASSERT_TRUE(hit.has_value());
  EXPECT_EQ(hit->id(), "Donner_D");
}

TEST(EditorAppTest, PathOperationsHandleOverlappingDonnerLetters) {
  const donner::tests::RequiredRunfile splashSource =
      donner::tests::ReadRequiredRunfile("donner_splash.svg");
  DONNER_REQUIRE_RUNFILE(splashSource);

  const auto applyOperation = [&](PathOperationKind operation) {
    EditorApp app;
    EXPECT_TRUE(app.loadFromString(splashSource.contents));

    auto donnerD = app.document().document().querySelector("#Donner_D");
    auto donnerO = app.document().document().querySelector("#Donner_O");
    EXPECT_TRUE(donnerD.has_value());
    EXPECT_TRUE(donnerO.has_value());
    if (!donnerD.has_value() || !donnerO.has_value()) {
      return std::optional<Path>();
    }

    app.applyMutation(
        EditorCommand::SetTransformCommand(*donnerO, Transform2d::Translate(Vector2d(-45.0, 0.0))));
    EXPECT_TRUE(app.flushFrame());

    donnerD = app.document().document().querySelector("#Donner_D");
    donnerO = app.document().document().querySelector("#Donner_O");
    EXPECT_TRUE(donnerD.has_value());
    EXPECT_TRUE(donnerO.has_value());
    if (!donnerD.has_value() || !donnerO.has_value()) {
      return std::optional<Path>();
    }

    const Box2d searchBounds =
        Box2d::Union(*donnerD->cast<svg::SVGGeometryElement>().worldBounds(),
                     *donnerO->cast<svg::SVGGeometryElement>().worldBounds());
    const std::optional<Vector2d> dOnly =
        FindMembershipSample(*donnerD, *donnerO, searchBounds, true, false);
    const std::optional<Vector2d> oOnly =
        FindMembershipSample(*donnerD, *donnerO, searchBounds, false, true);
    const std::optional<Vector2d> overlap =
        FindMembershipSample(*donnerD, *donnerO, searchBounds, true, true);
    EXPECT_TRUE(dOnly.has_value());
    EXPECT_TRUE(oOnly.has_value());
    EXPECT_TRUE(overlap.has_value());
    if (!dOnly.has_value() || !oOnly.has_value() || !overlap.has_value()) {
      return std::optional<Path>();
    }

    app.setSelection(std::vector<svg::SVGElement>{*donnerD, *donnerO});
    EXPECT_TRUE(app.applyPathOperation(operation));
    EXPECT_TRUE(app.flushFrame());

    EXPECT_EQ(app.selectedElements().size(), 1u);
    if (app.selectedElements().empty() ||
        !app.selectedElements().front().isa<svg::SVGPathElement>()) {
      return std::optional<Path>();
    }

    const std::optional<Path> spline =
        app.selectedElements().front().cast<svg::SVGPathElement>().computedSpline();
    EXPECT_TRUE(spline.has_value());
    if (!spline.has_value()) {
      return std::optional<Path>();
    }

    switch (operation) {
      case PathOperationKind::Union:
        EXPECT_TRUE(spline->isInside(*dOnly)) << spline->bounds() << " dOnly=" << *dOnly;
        EXPECT_TRUE(spline->isInside(*overlap)) << spline->bounds() << " overlap=" << *overlap;
        EXPECT_TRUE(spline->isInside(*oOnly)) << spline->bounds() << " oOnly=" << *oOnly;
        break;
      case PathOperationKind::Intersect:
        EXPECT_FALSE(spline->isInside(*dOnly));
        EXPECT_TRUE(spline->isInside(*overlap)) << spline->bounds() << " overlap=" << *overlap;
        EXPECT_FALSE(spline->isInside(*oOnly));
        break;
      case PathOperationKind::SubtractFront:
        EXPECT_TRUE(spline->isInside(*dOnly)) << spline->bounds() << " dOnly=" << *dOnly;
        EXPECT_FALSE(spline->isInside(*overlap));
        EXPECT_FALSE(spline->isInside(*oOnly));
        break;
      case PathOperationKind::SubtractBack:
        EXPECT_FALSE(spline->isInside(*dOnly));
        EXPECT_FALSE(spline->isInside(*overlap));
        EXPECT_TRUE(spline->isInside(*oOnly)) << spline->bounds() << " oOnly=" << *oOnly;
        break;
      case PathOperationKind::Exclude:
        EXPECT_TRUE(spline->isInside(*dOnly)) << spline->bounds() << " dOnly=" << *dOnly;
        EXPECT_FALSE(spline->isInside(*overlap));
        EXPECT_TRUE(spline->isInside(*oOnly)) << spline->bounds() << " oOnly=" << *oOnly;
        break;
    }

    return spline;
  };

  EXPECT_TRUE(applyOperation(PathOperationKind::Union).has_value());
  EXPECT_TRUE(applyOperation(PathOperationKind::Intersect).has_value());
  EXPECT_TRUE(applyOperation(PathOperationKind::SubtractFront).has_value());
  EXPECT_TRUE(applyOperation(PathOperationKind::SubtractBack).has_value());
  EXPECT_TRUE(applyOperation(PathOperationKind::Exclude).has_value());
}

TEST(EditorAppTest, HitTestRectFindsAllIntersectingElements) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kTrivialSvg));

  // r1 lives at (10,10..30,30), r2 at (50,50..70,70). A marquee
  // covering the full document grabs both.
  auto bothHits = app.hitTestRect(Box2d::FromXYWH(0.0, 0.0, 100.0, 100.0));
  EXPECT_EQ(bothHits.size(), 2u);

  // A marquee that only overlaps r1 returns just r1.
  auto r1Only = app.hitTestRect(Box2d::FromXYWH(5.0, 5.0, 20.0, 20.0));
  EXPECT_THAT(ElementIds(r1Only), ::testing::ElementsAre("r1"));

  // A marquee that misses both returns empty.
  auto noHits = app.hitTestRect(Box2d::FromXYWH(80.0, 80.0, 5.0, 5.0));
  EXPECT_TRUE(noHits.empty());

  // Edge contact (marquee touches r1's edge) counts as intersection.
  auto edgeHits = app.hitTestRect(Box2d::FromXYWH(30.0, 30.0, 5.0, 5.0));
  EXPECT_THAT(ElementIds(edgeHits), ::testing::ElementsAre("r1"));
}

TEST(EditorAppTest, MiterMarqueeIncludesTheTip) {
  EditorApp app;
  ASSERT_THAT(app.loadFromString(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="64" height="64">
      <path id="stroke" d="M20 36 L32 20 L44 36" fill="none" stroke="green"
            stroke-width="10" stroke-linejoin="miter" stroke-miterlimit="1.7"/>
    </svg>)svg"),
              testing::IsTrue());
  EXPECT_THAT(ElementIds(app.hitTestRect(Box2d::FromXYWH(31, 11.5, 2, 1))),
              testing::ElementsAre("stroke"));
  EXPECT_THAT(app.hitTestRect(Box2d::FromXYWH(31, 10, 2, 1)), testing::IsEmpty());
}

TEST(EditorAppTest, MarqueeResolvesUnitBearingStrokeWidth) {
  EditorApp app;
  ASSERT_THAT(app.loadFromString(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="80" height="80">
      <rect id="stroke" x="30" y="30" width="20" height="20" fill="none" stroke="black"
            font-size="10" stroke-width="2em"/>
    </svg>)svg"),
              testing::IsTrue());
  // 2em at font-size 10 resolves to 20px (10px half-width), so the left stroke's outer edge is at
  // x = 20. A marquee crossing x = 20 hits the 20px stroke, whereas raw numeric value 2 would only
  // reach x = 29 and miss [18, 22].
  EXPECT_THAT(ElementIds(app.hitTestRect(Box2d::FromXYWH(18, 35, 4, 10))),
              testing::ElementsAre("stroke"));
  EXPECT_THAT(app.hitTestRect(Box2d::FromXYWH(14, 35, 4, 10)), testing::IsEmpty());
}

TEST(EditorAppTest, HitTestRectUsesFilledShapeIntersectionNotAabb) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(
      R"(<svg xmlns="http://www.w3.org/2000/svg" width="120" height="120">
           <path id="triangle" d="M 10 10 L 100 10 L 10 100 Z" fill="red"/>
         </svg>)"));

  EXPECT_TRUE(app.hitTestRect(Box2d::FromXYWH(80.0, 80.0, 10.0, 10.0)).empty())
      << "The marquee intersects the triangle AABB, but not the filled triangle.";

  auto hits = app.hitTestRect(Box2d::FromXYWH(5.0, 5.0, 20.0, 20.0));
  EXPECT_THAT(ElementIds(hits), ::testing::ElementsAre("triangle"));
}

TEST(EditorAppTest, MarqueeEndsAtTheEdgeOfAScaledFill) {
  EditorApp app;
  ASSERT_THAT(app.loadFromString(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="400" height="400">
      <path id="notch" d="M 1 1 H 3 V 2 H 2 V 3 H 1 Z" fill="red" transform="scale(100)"/>
    </svg>)svg"),
              testing::IsTrue());

  // The marquees are in the notch, whose edge is at y = 200.
  EXPECT_THAT(app.hitTestRect(Box2d::FromXYWH(250, 205, 20, 20)), testing::IsEmpty());
  EXPECT_THAT(ElementIds(app.hitTestRect(Box2d::FromXYWH(250, 199, 20, 20))),
              testing::ElementsAre("notch"));
}

TEST(EditorAppTest, HitTestRectDoesNotSelectShapeThatContainsMarquee) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="200" height="200">
           <rect id="background" x="0" y="0" width="200" height="200" fill="white"/>
           <rect id="target" x="70" y="70" width="20" height="20" fill="red"/>
         </svg>)svg"));

  auto hits = app.hitTestRect(Box2d::FromXYWH(65.0, 65.0, 30.0, 30.0));
  EXPECT_THAT(ElementIds(hits), ::testing::ElementsAre("target"));
}

TEST(EditorAppTest, HitTestRectAppliesElementTransformToShapeIntersection) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="160" height="160">
           <path id="triangle" d="M 0 0 L 100 0 L 0 100 Z" fill="red"
                 transform="translate(20 30)"/>
         </svg>)svg"));

  EXPECT_TRUE(app.hitTestRect(Box2d::FromXYWH(100.0, 100.0, 10.0, 10.0)).empty())
      << "The marquee intersects the transformed AABB, but not the transformed fill.";

  auto hits = app.hitTestRect(Box2d::FromXYWH(15.0, 25.0, 30.0, 30.0));
  EXPECT_THAT(ElementIds(hits), ::testing::ElementsAre("triangle"));
}

TEST(EditorAppTest, HitTestRectSkipsSingularTransformedFill) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="120" height="120">
           <path id="collapsed" d="M 0 0 L 100 0 L 0 100 Z" fill="red"
                 transform="scale(0)"/>
         </svg>)svg"));

  EXPECT_TRUE(app.hitTestRect(Box2d::FromXYWH(20.0, 20.0, 10.0, 10.0)).empty());
}

TEST(EditorAppTest, HitTestRectUsesStrokeShapeIntersection) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(
      R"(<svg xmlns="http://www.w3.org/2000/svg" width="120" height="120">
           <path id="stroke" d="M 10 50 L 90 50" fill="none" stroke="black" stroke-width="10"/>
         </svg>)"));

  auto hits = app.hitTestRect(Box2d::FromXYWH(40.0, 53.0, 10.0, 4.0));
  EXPECT_THAT(ElementIds(hits), ::testing::ElementsAre("stroke"));
}

TEST(EditorAppTest, HitTestRectCoversStrokeCapAndJoinVariants) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="220" height="120">
           <path id="round-cap" d="M 10 10 L 50 10" fill="none" stroke="black"
                 stroke-width="8" stroke-linecap="round"/>
           <path id="square-cap" d="M 10 30 L 50 30" fill="none" stroke="black"
                 stroke-width="8" stroke-linecap="square"/>
           <path id="round-join" d="M 80 35 L 100 55 L 120 35" fill="none"
                 stroke="black" stroke-width="8" stroke-linejoin="round"/>
           <path id="bevel-join" d="M 140 10 L 160 30 L 180 10" fill="none"
                 stroke="black" stroke-width="8" stroke-linejoin="bevel"/>
           <path id="miter-join" d="M 140 35 L 160 55 L 180 35" fill="none"
                 stroke="black" stroke-width="8" stroke-linejoin="miter"/>
         </svg>)svg"));

  std::vector<std::string> hitIds;
  for (const svg::SVGGraphicsElement& hit :
       app.hitTestRect(Box2d::FromXYWH(0.0, 0.0, 220.0, 120.0))) {
    hitIds.push_back(std::string(hit.id().str()));
  }

  EXPECT_THAT(hitIds, ::testing::UnorderedElementsAre("round-cap", "square-cap", "round-join",
                                                      "bevel-join", "miter-join"));
}

TEST(EditorAppTest, HitTestRectSelectsTextRootNotXmlTextNodeChildren) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(
      R"(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
           <text id="label" x="5" y="15">Hello</text>
           <rect id="r1" x="10" y="10" width="20" height="20" fill="red"/>
         </svg>)"));

  // The marquee returns the <text> ROOT (selectable like any design-tool
  // object) plus the rect; the text's raw XML data child never appears and
  // never breaks the walk.
  auto hits = app.hitTestRect(Box2d::FromXYWH(0.0, 0.0, 100.0, 100.0));
  EXPECT_THAT(ElementIds(hits), ::testing::ElementsAre("label", "r1"));
}

TEST(EditorAppTest, MarqueeAndSelectAllTargetUseInstances) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="200" height="200">
      <defs><g id="pair">
        <rect id="source" width="10" height="10"/>
        <rect x="30" width="10" height="10"/>
      </g></defs>
      <use id="first" href="#pair" x="40" y="20"/>
      <use id="second" href="#pair" x="100" y="20"/>
    </svg>)svg"));

  EXPECT_THAT(ElementIds(app.selectableElements()), testing::ElementsAre("first", "second"));
  EXPECT_THAT(ElementIds(app.hitTestRect(Box2d::FromXYWH(38, 18, 14, 14))),
              testing::ElementsAre("first"));
  EXPECT_THAT(ElementIds(app.hitTestRect(Box2d::FromXYWH(98, 18, 14, 14))),
              testing::ElementsAre("second"));
  EXPECT_THAT(app.hitTestRect(Box2d::FromXYWH(55, 18, 10, 14)), testing::IsEmpty());
}

TEST(EditorAppTest, UseMarqueeTestsThePaintedPathInsteadOfItsBoundingBox) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="200" height="140">
      <defs>
        <path id="triangle" d="M0 0 H40 L0 40 Z"/>
        <circle id="circle" cx="20" cy="20" r="20"/>
        <path id="stroke" d="M0 0 H30" fill="none" stroke="black" stroke-width="10"
              stroke-linecap="square"/>
      </defs>
      <use id="triangle-instance" href="#triangle" x="10" y="10"/>
      <use id="circle-instance" href="#circle" x="80" y="10"/>
      <use id="stroke-instance" href="#stroke" x="20" y="90"/>
    </svg>)svg"));

  EXPECT_THAT(app.hitTestRect(Box2d::FromXYWH(43, 29, 14, 8)), testing::IsEmpty());
  EXPECT_THAT(ElementIds(app.hitTestRect(Box2d::FromXYWH(86, 14, 8, 4))),
              testing::ElementsAre("circle-instance"));
  EXPECT_THAT(app.hitTestRect(Box2d::FromXYWH(97, 27, 6, 6)), testing::IsEmpty());
  EXPECT_THAT(ElementIds(app.hitTestRect(Box2d::FromXYWH(12, 87, 6, 6))),
              testing::ElementsAre("stroke-instance"));
}

TEST(EditorAppTest, IsolatedUseMarqueeRetainsItsShapeUnderRotation) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
      <defs><g id="definition"><rect id="source" x="1" y="1" width=".3" height=".3"/></g></defs>
      <use id="instance" href="#definition" transform="translate(30 30) rotate(45)"/>
    </svg>)svg"));
  const auto instance = app.document().document().querySelector("#instance");
  ASSERT_THAT(instance, testing::Ne(std::nullopt));
  ASSERT_TRUE(app.enterUseEdit(*instance));

  EXPECT_THAT(app.hitTestRect(Box2d::FromXYWH(29, 29, 2, 2)), testing::IsEmpty());
  EXPECT_THAT(ElementIds(app.hitTestRect(Box2d::FromXYWH(29.5, 31.2, 1, 1))),
              testing::ElementsAre("source"));
}

TEST(EditorAppTest, NestedUseIsolationIgnoresOverlappingSiblingsOutsideTheEditingScope) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
      <defs><g id="definition">
        <g id="inner"><rect id="target" width="40" height="40"/></g>
        <rect id="occluder" width="40" height="40"/>
      </g></defs>
      <use id="instance" href="#definition"/>
    </svg>)svg"));
  const auto instance = app.document().document().querySelector("#instance");
  const auto inner = app.document().document().querySelector("#inner");
  ASSERT_THAT(instance, testing::Ne(std::nullopt));
  ASSERT_THAT(inner, testing::Ne(std::nullopt));
  ASSERT_TRUE(app.enterUseEdit(*instance));
  ASSERT_TRUE(app.enterGroupEdit(*inner));

  const auto hit = app.hitTest(Vector2d(20, 20));
  ASSERT_THAT(hit, testing::Ne(std::nullopt));
  EXPECT_EQ(hit->id(), "target");
}

TEST(EditorAppTest, UseTextHitGeometryUsesTheInstanceFontSize) {
  if (!svg::IsTextBuiltIn()) {
    GTEST_SKIP() << "Text is not built into this configuration";
  }
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="300" height="100">
      <defs><g id="definition"><text id="label" x="0" y="40">MMMMMMMM</text></g></defs>
      <use id="instance" href="#definition" font-size="10"/>
    </svg>)svg"));
  auto instance = app.document().document().querySelector("#instance");
  ASSERT_THAT(instance, testing::Ne(std::nullopt));
  ASSERT_TRUE(app.enterUseEdit(*instance));

  EXPECT_FALSE(app.hitTest(Vector2d(250, 20)).has_value());
  instance->setAttribute("font-size", "40");
  const auto hit = app.hitTest(Vector2d(250, 20));
  ASSERT_THAT(hit, testing::Ne(std::nullopt));
  EXPECT_EQ(hit->id(), "label");
  instance->setAttribute("font-size", "10");
  EXPECT_FALSE(app.hitTest(Vector2d(250, 20)).has_value());
}

TEST(EditorAppTest, UseMarqueeDoesNotHitAnEmptyCornerOfARotatedImageBounds) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
      <defs>
        <image id="image" width="20" height="20"
          href="data:image/gif;base64,R0lGODlhAQABAIABAP8AAP///yH5BAEAAAEALAAAAAABAAEAAAICTAEAOw=="/>
      </defs>
      <use id="instance" href="#image" transform="translate(50 50) rotate(45)"/>
    </svg>)svg"));
  const Box2d emptyCorner = Box2d::FromXYWH(35, 50, 4, 4);
  const Box2d imageEdge = Box2d::FromXYWH(38, 60, 8, 8);
  EXPECT_THAT(app.hitTestRect(emptyCorner), testing::IsEmpty());
  EXPECT_THAT(ElementIds(app.hitTestRect(imageEdge)), testing::ElementsAre("instance"));

  const auto instance = app.document().document().querySelector("#instance");
  ASSERT_THAT(instance, testing::Ne(std::nullopt));
  ASSERT_TRUE(app.enterUseEdit(*instance));
  EXPECT_THAT(app.hitTestRect(emptyCorner), testing::IsEmpty());
  EXPECT_THAT(ElementIds(app.hitTestRect(imageEdge)), testing::ElementsAre("image"));
}

TEST(EditorAppTest, HitTestRectReturnsEmptyWithoutDocument) {
  EditorApp app;
  EXPECT_TRUE(app.hitTestRect(Box2d::FromXYWH(0.0, 0.0, 100.0, 100.0)).empty());
}

TEST(EditorAppTest, SyncDirtyFromSourceClearsWhenTextReturnsToCleanBaseline) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kTrivialSvg));

  app.setCleanSourceText(kTrivialSvg);
  EXPECT_FALSE(app.isDirty());

  const std::string edited = std::string(kTrivialSvg) + "\n<!-- edit -->\n";
  app.syncDirtyFromSource(edited);
  EXPECT_TRUE(app.isDirty());

  app.syncDirtyFromSource(kTrivialSvg);
  EXPECT_FALSE(app.isDirty());
}

TEST(EditorAppTest, RevertToCleanSourceReloadsLastSavedDocument) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kTrivialSvg));
  app.setCleanSourceText(kTrivialSvg);

  auto rect = app.document().document().querySelector("#r1");
  ASSERT_TRUE(rect.has_value());
  app.setSelection(*rect);

  constexpr std::string_view kEditedSvg =
      R"(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
         <circle id="replacement" cx="25" cy="25" r="10" fill="green"/>
       </svg>)";
  app.applyMutation(EditorCommand::ReplaceDocumentCommand(std::string(kEditedSvg)));
  ASSERT_TRUE(app.flushFrame());
  EXPECT_TRUE(app.isDirty());
  EXPECT_FALSE(app.document().document().querySelector("#r1").has_value());
  auto replacement = app.document().document().querySelector("#replacement");
  ASSERT_TRUE(replacement.has_value());
  app.setSelection(*replacement);
  EXPECT_TRUE(app.hasSelection());

  ASSERT_TRUE(app.revertToCleanSource());
  EXPECT_FALSE(app.isDirty());
  EXPECT_FALSE(app.hasSelection());
  EXPECT_TRUE(app.document().document().querySelector("#r1").has_value());
  EXPECT_FALSE(app.document().document().querySelector("#replacement").has_value());
}

/// A rendered image placed in a pane, with the document-space viewBox it depicts.
struct DrawingViewportLayout {
  Vector2d imageOrigin;   //!< Displayed image origin in logical UI coordinates.
  Vector2d imageSize;     //!< Displayed image dimensions in logical UI pixels.
  Box2d documentViewBox;  //!< Document-space bounds represented by the image.

  /// Map a screen point into the document, or return no value when the image is empty.
  /// @param screenPoint Point in logical UI coordinates.
  [[nodiscard]] std::optional<Vector2d> screenToDocument(const Vector2d& screenPoint) const {
    if (imageSize.x <= 0.0 || imageSize.y <= 0.0) {
      return std::nullopt;
    }
    const double normalizedX = (screenPoint.x - imageOrigin.x) / imageSize.x;
    const double normalizedY = (screenPoint.y - imageOrigin.y) / imageSize.y;
    return Vector2d(documentViewBox.topLeft.x + normalizedX * documentViewBox.width(),
                    documentViewBox.topLeft.y + normalizedY * documentViewBox.height());
  }
};

/// Centers an image of \p imageSize in the pane, then offsets it by \p panOffset.
/// @param contentOrigin Top-left screen position of the pane.
/// @param availableRegionSize Size of the pane in screen coordinates.
/// @param imageSize Displayed image size in screen coordinates.
/// @param panOffset Pan offset in screen coordinates.
/// @param documentViewBox Document-space viewBox the image depicts.
DrawingViewportLayout ComputeDrawingViewportLayout(const Vector2d& contentOrigin,
                                                   const Vector2d& availableRegionSize,
                                                   const Vector2d& imageSize,
                                                   const Vector2d& panOffset,
                                                   const Box2d& documentViewBox) {
  DrawingViewportLayout result;
  result.imageSize = imageSize;
  result.documentViewBox = documentViewBox;
  result.imageOrigin =
      Vector2d(contentOrigin.x + (availableRegionSize.x - imageSize.x) * 0.5 + panOffset.x,
               contentOrigin.y + (availableRegionSize.y - imageSize.y) * 0.5 + panOffset.y);
  return result;
}

// Regression for the "scale is wrong, clicks land on the background" bug in
// the editor's main loop. Replays the per-frame sequence the editor ran when
// the bug was found, with the pane layout reproduced locally above (the editor
// now maps the pane through `ViewportState`):
//   1. Load a document whose intrinsic viewBox differs from the editor pane.
//   2. Set the canvas size to the pane size (the renderer draws a
//      pane-sized bitmap that the user sees).
//   3. Snapshot `cachedDocViewBox` from the document transform the way the
//      render-request path does.
//   4. Build a `DrawingViewportLayout` with the full pane filled at zoom=1,
//      pan=0, and ask `screenToDocument` to map the pane center.
//
// The pane center must hit the center of the viewBox. `canvasFromDocument`
// bakes in the preserveAspectRatio scale + letterbox offset, so click math
// needs its inverse - leaving it un-inverted (or worse, using the old
// misnamed `documentFromCanvasTransform()`) is exactly the "I keep selecting
// the background when I'm trying to click on a letter path" failure mode.
TEST(EditorAppTest, CenterClickOnPaneHitsCenterOfDocumentViewBox) {
  // donner_splash.svg shape: viewBox 892x512 rendered into a ~square pane.
  constexpr std::string_view kViewBoxDoc =
      R"(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 892 512">
           <rect id="fill" x="0" y="0" width="892" height="512" fill="white"/>
           <rect id="target" x="436" y="246" width="20" height="20" fill="red"/>
         </svg>)";

  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kViewBoxDoc));

  // Pane is 720x800 - narrower than the 892-wide viewBox, so with the
  // default preserveAspectRatio="xMidYMid meet" the rendered content is
  // vertically letterboxed inside the pane.
  constexpr int kPaneW = 720;
  constexpr int kPaneH = 800;
  app.document().document().setCanvasSize(kPaneW, kPaneH);

  // Auto-fit may shrink the canvas to preserve the document's aspect
  // ratio - the renderer draws at this size, not at the pane size.
  // This is what main.cc re-reads as `currentCanvasSize` after calling
  // `setCanvasSize`.
  const Vector2i renderedCanvas = app.document().document().canvasSize();
  ASSERT_GT(renderedCanvas.x, 0);
  ASSERT_GT(renderedCanvas.y, 0);

  // Same snapshot code as main.cc at render-request time. `canvasFromDoc`
  // maps viewBox points to canvas pixels (see
  // `SVGDocument.CanvasFromDocumentTransformScaling`), so click math wants
  // the reverse direction.
  const Transform2d docFromCanvas =
      app.document().document().canvasFromDocumentTransform().inverse();
  const Box2d canvasBox = Box2d::FromXYWH(0.0, 0.0, static_cast<double>(renderedCanvas.x),
                                          static_cast<double>(renderedCanvas.y));
  const Box2d cachedDocViewBox = docFromCanvas.transformBox(canvasBox);

  // Pane lives at screen origin (0, 0). zoom=1, pan=0, so imageSize
  // matches the rendered canvas (720x413), vertically centered in the
  // 720x800 pane by `ComputeDrawingViewportLayout`.
  const DrawingViewportLayout layout = ComputeDrawingViewportLayout(
      Vector2d(0.0, 0.0), Vector2d(kPaneW, kPaneH), Vector2d(renderedCanvas.x, renderedCanvas.y),
      Vector2d(0.0, 0.0), cachedDocViewBox);

  // Image should be vertically centered: origin y = (800-413)/2 = 193.5.
  EXPECT_DOUBLE_EQ(layout.imageOrigin.x, 0.0);
  EXPECT_DOUBLE_EQ(layout.imageOrigin.y, (kPaneH - renderedCanvas.y) / 2.0);

  // A click at the center of the pane must land at the center of the
  // viewBox (892/2, 512/2) = (446, 256) - which is inside #target.
  const auto center = layout.screenToDocument(Vector2d(kPaneW / 2.0, kPaneH / 2.0));
  ASSERT_TRUE(center.has_value());
  EXPECT_NEAR(center->x, 446.0, 1.0) << "center=" << *center;
  EXPECT_NEAR(center->y, 256.0, 1.0) << "center=" << *center;

  // And the same point should hit-test to #target (not the background
  // #fill rect).
  auto hit = app.hitTest(*center);
  ASSERT_TRUE(hit.has_value());
  EXPECT_EQ(hit->id(), "target");
}

constexpr std::string_view kThreeRects =
    R"(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
         <rect id="r1" x="0" y="0" width="10" height="10" fill="red"/>
         <rect id="r2" x="10" y="0" width="10" height="10" fill="green"/>
         <rect id="r3" x="20" y="0" width="10" height="10" fill="blue"/>
       </svg>)";

std::vector<std::string> ChildIds(EditorApp& app) {
  std::vector<std::string> ids;
  const svg::SVGElement root = app.document().document().svgElement();
  for (std::optional<svg::SVGElement> child = root.firstChild(); child.has_value();
       child = child->nextSibling()) {
    if (const std::optional<RcString> id = child->getAttribute("id"); id.has_value()) {
      ids.push_back(std::string(id->str()));
    }
  }
  return ids;
}

void SelectById(EditorApp& app, std::string_view id) {
  const std::optional<svg::SVGElement> element =
      app.document().document().querySelector("#" + std::string(id));
  ASSERT_TRUE(element.has_value()) << "missing #" << id;
  app.setSelection(*element);
}

TEST(EditorAppReorderTest, BringForwardMovesElementOneLater) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(std::string(kThreeRects)));
  SelectById(app, "r1");
  EXPECT_TRUE(app.reorderSelectedElement(EditorApp::ZOrder::BringForward));
  ASSERT_TRUE(app.flushFrame());
  EXPECT_THAT(ChildIds(app), ::testing::ElementsAre("r2", "r1", "r3"));
}

TEST(EditorAppReorderTest, SendBackwardMovesElementOneEarlier) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(std::string(kThreeRects)));
  SelectById(app, "r3");
  EXPECT_TRUE(app.reorderSelectedElement(EditorApp::ZOrder::SendBackward));
  ASSERT_TRUE(app.flushFrame());
  EXPECT_THAT(ChildIds(app), ::testing::ElementsAre("r1", "r3", "r2"));
}

TEST(EditorAppReorderTest, BringToFrontMovesElementToLast) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(std::string(kThreeRects)));
  SelectById(app, "r1");
  EXPECT_TRUE(app.reorderSelectedElement(EditorApp::ZOrder::BringToFront));
  ASSERT_TRUE(app.flushFrame());
  EXPECT_THAT(ChildIds(app), ::testing::ElementsAre("r2", "r3", "r1"));
}

TEST(EditorAppReorderTest, SendToBackMovesElementToFirst) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(std::string(kThreeRects)));
  SelectById(app, "r3");
  EXPECT_TRUE(app.reorderSelectedElement(EditorApp::ZOrder::SendToBack));
  ASSERT_TRUE(app.flushFrame());
  EXPECT_THAT(ChildIds(app), ::testing::ElementsAre("r3", "r1", "r2"));
}

TEST(EditorAppReorderTest, ReorderIsOneUndoEntryAndUndoRestoresExactSourceBytes) {
  // A cleanly-indented document: after the reorder the moved element must land on its own
  // indented line (no orphaned blank line), and a single undo must restore the exact prior
  // bytes. loadFromString clears the undo timeline, so the reorder is the only entry.
  constexpr std::string_view kIndentedThreeRects =
      "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"100\" height=\"100\">\n"
      "  <rect id=\"r1\" x=\"0\" y=\"0\" width=\"10\" height=\"10\"/>\n"
      "  <rect id=\"r2\" x=\"10\" y=\"0\" width=\"10\" height=\"10\"/>\n"
      "  <rect id=\"r3\" x=\"20\" y=\"0\" width=\"10\" height=\"10\"/>\n"
      "</svg>";
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(std::string(kIndentedThreeRects)));
  const std::string before(app.document().document().source());
  EXPECT_FALSE(app.canUndo());

  SelectById(app, "r1");
  EXPECT_TRUE(app.reorderSelectedElement(EditorApp::ZOrder::BringToFront));
  ASSERT_TRUE(app.flushFrame());

  EXPECT_EQ(std::string(app.document().document().source()),
            "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"100\" height=\"100\">\n"
            "  <rect id=\"r2\" x=\"10\" y=\"0\" width=\"10\" height=\"10\"/>\n"
            "  <rect id=\"r3\" x=\"20\" y=\"0\" width=\"10\" height=\"10\"/>\n"
            "  <rect id=\"r1\" x=\"0\" y=\"0\" width=\"10\" height=\"10\"/>\n"
            "</svg>");

  ASSERT_TRUE(app.canUndo());
  app.undo();
  ASSERT_TRUE(app.flushFrame());

  EXPECT_EQ(std::string(app.document().document().source()), before);
  EXPECT_FALSE(app.canUndo()) << "a reorder must be a single undo entry";
  EXPECT_TRUE(app.canRedo());
}

TEST(EditorAppReorderTest, ReflectsTheMoveIntoTheSourceText) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(std::string(kThreeRects)));
  SelectById(app, "r1");
  EXPECT_TRUE(app.reorderSelectedElement(EditorApp::ZOrder::BringToFront));
  ASSERT_TRUE(app.flushFrame());
  // The DOM move is reflected back into the source by structured editing - the
  // source order must match the new DOM order (no source-string surgery).
  const std::string source(app.document().document().source());
  const std::size_t r1 = source.find("id=\"r1\"");
  const std::size_t r2 = source.find("id=\"r2\"");
  const std::size_t r3 = source.find("id=\"r3\"");
  ASSERT_NE(r1, std::string::npos) << source;
  ASSERT_NE(r2, std::string::npos) << source;
  ASSERT_NE(r3, std::string::npos) << source;
  EXPECT_LT(r2, r3) << source;
  EXPECT_LT(r3, r1) << source;
}

constexpr std::string_view kIndentedGroups =
    "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"100\" height=\"100\">\n"
    "  <g id=\"a\">\n"
    "    <rect width=\"10\" height=\"10\"/>\n"
    "  </g>\n"
    "  <g id=\"b\">\n"
    "    <circle r=\"5\"/>\n"
    "  </g>\n"
    "  <rect id=\"c\" width=\"10\" height=\"10\"/>\n"
    "</svg>";

/// Tag name of the first element that matches \p selector.
std::optional<RcString> TagOf(EditorApp& app, std::string_view selector) {
  const std::optional<svg::SVGElement> element = app.document().document().querySelector(selector);
  return element.has_value() ? std::optional<RcString>(element->tagName().name) : std::nullopt;
}

/// Expect one undo step that restores \p before.
void ExpectUndoRestores(EditorApp& app, std::string_view before) {
  ASSERT_TRUE(app.canUndo());
  app.undo();
  ASSERT_TRUE(app.flushFrame());
  EXPECT_EQ(app.document().document().source(), before);
}

TEST(EditorAppReorderTest, MovesIndentedGroupWithItsChildren) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(std::string(kIndentedGroups)));
  SelectById(app, "a");

  ASSERT_TRUE(app.reorderSelectedElement(EditorApp::ZOrder::BringToFront));
  ASSERT_TRUE(app.flushFrame());

  EXPECT_THAT(ChildIds(app), ::testing::ElementsAre("b", "c", "a"));
  EXPECT_THAT(TagOf(app, "#a > rect"), ::testing::Optional(::testing::Eq("rect")));
  ExpectUndoRestores(app, kIndentedGroups);
}

TEST(EditorAppReorderTest, DragsIndentedGroupBeforeSibling) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(std::string(kIndentedGroups)));

  ASSERT_TRUE(app.reorderElementBeforeSibling(*app.document().document().querySelector("#b"),
                                              app.document().document().querySelector("#a")));
  ASSERT_TRUE(app.flushFrame());

  EXPECT_THAT(ChildIds(app), ::testing::ElementsAre("b", "a", "c"));
  EXPECT_THAT(TagOf(app, "#b > circle"), ::testing::Optional(::testing::Eq("circle")));
  ExpectUndoRestores(app, kIndentedGroups);
}

std::optional<std::string> AttributeOf(EditorApp& app, std::string_view id,
                                       std::string_view attributeName) {
  const std::optional<svg::SVGElement> element =
      app.document().document().querySelector("#" + std::string(id));
  if (!element.has_value()) {
    return std::nullopt;
  }
  const std::optional<RcString> value = element->getAttribute(attributeName);
  return value.has_value() ? std::optional<std::string>(std::string(value->str())) : std::nullopt;
}

Entity EntityOf(EditorApp& app, std::string_view id) {
  const std::optional<svg::SVGElement> element =
      app.document().document().querySelector("#" + std::string(id));
  return element.has_value() ? element->entity() : Entity(entt::null);
}

// Hiding a layer is its own undo step: Cmd+Z restores visibility and nothing else, and the
// earlier edit stays applied. Before the fix the toggle recorded no entry, so undo reversed the
// reorder instead and the layer stayed hidden.
TEST(EditorAppLayerToggleUndoTest, HideIsOneUndoStepThatLeavesEarlierEditsApplied) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(std::string(kThreeRects)));
  SelectById(app, "r1");
  ASSERT_TRUE(app.reorderSelectedElement(EditorApp::ZOrder::BringToFront));
  ASSERT_TRUE(app.flushFrame());
  ASSERT_THAT(ChildIds(app), ::testing::ElementsAre("r2", "r3", "r1"));
  const Entity r2Entity = EntityOf(app, "r2");

  app.setElementVisible(app.document().document().querySelector("#r2").value(), false);
  ASSERT_TRUE(app.flushFrame());
  ASSERT_THAT(AttributeOf(app, "r2", "display"),
              ::testing::Optional(::testing::Eq(std::string("none"))));
  EXPECT_THAT(app.undoTimeline().nextUndoLabel(), ::testing::Optional(::testing::Eq("Hide layer")));

  app.undo();
  ASSERT_TRUE(app.flushFrame());
  EXPECT_THAT(AttributeOf(app, "r2", "display"), ::testing::Eq(std::nullopt));
  EXPECT_THAT(std::string(app.document().document().source()),
              ::testing::Not(::testing::HasSubstr("display=")));
  EXPECT_THAT(ChildIds(app), ::testing::ElementsAre("r2", "r3", "r1"))
      << "undoing the hide must not also undo the earlier reorder";
  EXPECT_EQ(EntityOf(app, "r2"), r2Entity) << "the undo must edit the element in place";

  app.redo();
  ASSERT_TRUE(app.flushFrame());
  EXPECT_THAT(AttributeOf(app, "r2", "display"),
              ::testing::Optional(::testing::Eq(std::string("none"))));
  EXPECT_THAT(ChildIds(app), ::testing::ElementsAre("r2", "r3", "r1"));
}

TEST(EditorAppLayerToggleUndoTest, ShowIsOneUndoStepThatRestoresHiddenState) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(std::string(kThreeRects)));
  app.setElementVisible(app.document().document().querySelector("#r1").value(), false);
  ASSERT_TRUE(app.flushFrame());
  app.setElementVisible(app.document().document().querySelector("#r1").value(), true);
  ASSERT_TRUE(app.flushFrame());
  ASSERT_THAT(AttributeOf(app, "r1", "display"),
              ::testing::Optional(::testing::Eq(std::string("inline"))));
  EXPECT_THAT(app.undoTimeline().nextUndoLabel(), ::testing::Optional(::testing::Eq("Show layer")));

  app.undo();
  ASSERT_TRUE(app.flushFrame());
  EXPECT_THAT(AttributeOf(app, "r1", "display"),
              ::testing::Optional(::testing::Eq(std::string("none"))));

  app.undo();
  ASSERT_TRUE(app.flushFrame());
  EXPECT_THAT(AttributeOf(app, "r1", "display"), ::testing::Eq(std::nullopt));
  EXPECT_FALSE(app.canUndo()) << "hide and show are one entry each";
}

TEST(EditorAppLayerToggleUndoTest, UndoHideRestoresAuthoredDisplayValue) {
  constexpr std::string_view kBlockDisplay =
      R"(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
           <rect id="r1" x="10" y="10" width="20" height="20" display="block"/>
         </svg>)";
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(std::string(kBlockDisplay)));
  app.setElementVisible(app.document().document().querySelector("#r1").value(), false);
  ASSERT_TRUE(app.flushFrame());
  ASSERT_THAT(AttributeOf(app, "r1", "display"),
              ::testing::Optional(::testing::Eq(std::string("none"))));

  app.undo();
  ASSERT_TRUE(app.flushFrame());
  EXPECT_THAT(AttributeOf(app, "r1", "display"),
              ::testing::Optional(::testing::Eq(std::string("block"))));
}

// Show restores an authored `display` value; undoing that Show and showing again must restore the
// same value rather than falling back to `display="inline"`.
TEST(EditorAppLayerToggleUndoTest, ShowAfterUndoneShowRestoresAuthoredDisplayValue) {
  constexpr std::string_view kBlockDisplay =
      R"(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
           <rect id="r1" x="10" y="10" width="20" height="20" display="block"/>
         </svg>)";
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(std::string(kBlockDisplay)));
  app.setElementVisible(app.document().document().querySelector("#r1").value(), false);
  ASSERT_TRUE(app.flushFrame());
  app.setElementVisible(app.document().document().querySelector("#r1").value(), true);
  ASSERT_TRUE(app.flushFrame());
  ASSERT_THAT(AttributeOf(app, "r1", "display"),
              ::testing::Optional(::testing::Eq(std::string("block"))));

  app.undo();
  ASSERT_TRUE(app.flushFrame());
  ASSERT_THAT(AttributeOf(app, "r1", "display"),
              ::testing::Optional(::testing::Eq(std::string("none"))));

  app.setElementVisible(app.document().document().querySelector("#r1").value(), true);
  ASSERT_TRUE(app.flushFrame());
  EXPECT_THAT(AttributeOf(app, "r1", "display"),
              ::testing::Optional(::testing::Eq(std::string("block"))));
}

// Redoing a lock deselects the layer, as locking it did, so a locked element is never left
// selected.
TEST(EditorAppLayerToggleUndoTest, RedoLockDeselectsTheLayer) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(std::string(kThreeRects)));
  app.setElementLocked(app.document().document().querySelector("#r1").value(), true);
  ASSERT_TRUE(app.flushFrame());
  app.undo();
  ASSERT_TRUE(app.flushFrame());
  SelectById(app, "r1");
  ASSERT_THAT(app.selectedElements(), ::testing::SizeIs(1));

  app.redo();
  ASSERT_TRUE(app.flushFrame());
  EXPECT_THAT(AttributeOf(app, "r1", kLockedAttributeName),
              ::testing::Optional(::testing::Eq(std::string(kLockedAttributeValue))));
  EXPECT_THAT(app.selectedElements(), ::testing::IsEmpty());
}

// A hide recorded before a document reparse still undoes against the reparsed element.
TEST(EditorAppLayerToggleUndoTest, HideUndoResolvesElementAfterDocumentReparse) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(std::string(kThreeRects)));
  app.setElementVisible(app.document().document().querySelector("#r2").value(), false);
  ASSERT_TRUE(app.flushFrame());
  SelectById(app, "r3");
  ASSERT_TRUE(app.deleteSelectionWithUndo());
  ASSERT_TRUE(app.flushFrame());
  ASSERT_THAT(ChildIds(app), ::testing::ElementsAre("r1", "r2"));

  app.undo();  // Restores the deleted element by reparsing the captured source.
  ASSERT_TRUE(app.flushFrame());
  ASSERT_THAT(ChildIds(app), ::testing::ElementsAre("r1", "r2", "r3"));
  ASSERT_THAT(AttributeOf(app, "r2", "display"),
              ::testing::Optional(::testing::Eq(std::string("none"))));

  app.undo();
  ASSERT_TRUE(app.flushFrame());
  EXPECT_THAT(AttributeOf(app, "r2", "display"), ::testing::Eq(std::nullopt));
  EXPECT_THAT(ChildIds(app), ::testing::ElementsAre("r1", "r2", "r3"));

  app.redo();
  ASSERT_TRUE(app.flushFrame());
  EXPECT_THAT(AttributeOf(app, "r2", "display"),
              ::testing::Optional(::testing::Eq(std::string("none"))));
}

// Lock and unlock are each one undo step, so Cmd+Z after locking unlocks the layer instead of
// reverting the edit made before it.
TEST(EditorAppLayerToggleUndoTest, LockAndUnlockAreEachOneUndoStep) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(std::string(kThreeRects)));
  SelectById(app, "r3");
  ASSERT_TRUE(app.reorderSelectedElement(EditorApp::ZOrder::SendToBack));
  ASSERT_TRUE(app.flushFrame());
  ASSERT_THAT(ChildIds(app), ::testing::ElementsAre("r3", "r1", "r2"));

  app.setElementLocked(app.document().document().querySelector("#r1").value(), true);
  ASSERT_TRUE(app.flushFrame());
  ASSERT_THAT(AttributeOf(app, "r1", kLockedAttributeName),
              ::testing::Optional(::testing::Eq(std::string(kLockedAttributeValue))));
  EXPECT_THAT(app.undoTimeline().nextUndoLabel(), ::testing::Optional(::testing::Eq("Lock layer")));

  app.undo();
  ASSERT_TRUE(app.flushFrame());
  EXPECT_THAT(AttributeOf(app, "r1", kLockedAttributeName), ::testing::Eq(std::nullopt));
  EXPECT_THAT(ChildIds(app), ::testing::ElementsAre("r3", "r1", "r2"))
      << "undoing the lock must not also undo the earlier reorder";

  app.redo();
  ASSERT_TRUE(app.flushFrame());
  EXPECT_THAT(AttributeOf(app, "r1", kLockedAttributeName),
              ::testing::Optional(::testing::Eq(std::string(kLockedAttributeValue))));

  app.setElementLocked(app.document().document().querySelector("#r1").value(), false);
  ASSERT_TRUE(app.flushFrame());
  ASSERT_THAT(AttributeOf(app, "r1", kLockedAttributeName), ::testing::Eq(std::nullopt));
  EXPECT_THAT(app.undoTimeline().nextUndoLabel(),
              ::testing::Optional(::testing::Eq("Unlock layer")));

  app.undo();
  ASSERT_TRUE(app.flushFrame());
  EXPECT_THAT(AttributeOf(app, "r1", kLockedAttributeName),
              ::testing::Optional(::testing::Eq(std::string(kLockedAttributeValue))));
}

TEST(EditorAppGroupTest, GroupsAdjacentElementsAndUndoRestoresExactSource) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(std::string(kThreeRects)));
  const std::string sourceBefore(app.document().document().source());
  const auto r1 = app.document().document().querySelector("#r1");
  const auto r2 = app.document().document().querySelector("#r2");
  ASSERT_TRUE(r1.has_value());
  ASSERT_TRUE(r2.has_value());
  app.setSelection(std::vector<svg::SVGElement>{*r2, *r1});

  EXPECT_TRUE(app.groupSelectionAvailability().canApply);
  ASSERT_TRUE(app.groupSelection());
  ASSERT_TRUE(app.flushFrame());

  const svg::SVGElement root = app.document().document().svgElement();
  ASSERT_TRUE(root.firstChild().has_value());
  const svg::SVGElement group = *root.firstChild();
  EXPECT_EQ(group.tryType(), svg::ElementType::G);
  ASSERT_TRUE(group.firstChild().has_value());
  EXPECT_EQ(group.firstChild()->id(), "r1");
  ASSERT_TRUE(group.firstChild()->nextSibling().has_value());
  EXPECT_EQ(group.firstChild()->nextSibling()->id(), "r2");
  ASSERT_TRUE(group.nextSibling().has_value());
  EXPECT_EQ(group.nextSibling()->id(), "r3");
  ASSERT_EQ(app.selectedElements().size(), 1u);
  EXPECT_EQ(app.selectedElements().front(), group);

  ASSERT_TRUE(app.canUndo());
  app.undo();
  ASSERT_TRUE(app.flushFrame());
  EXPECT_EQ(std::string(app.document().document().source()), sourceBefore);
  EXPECT_FALSE(app.canUndo());
}

TEST(EditorAppGroupTest, UngroupsAttributeFreeGroupAndSelectsChildren) {
  constexpr std::string_view kGrouped =
      R"(<svg xmlns="http://www.w3.org/2000/svg"><g><rect id="a"/><circle id="b"/></g><path id="c"/></svg>)";
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(std::string(kGrouped)));
  const svg::SVGElement group = *app.document().document().svgElement().firstChild();
  app.setSelection(group);

  EXPECT_TRUE(app.ungroupSelectionAvailability().canApply);
  ASSERT_TRUE(app.ungroupSelection());
  ASSERT_TRUE(app.flushFrame());

  EXPECT_THAT(ChildIds(app), ::testing::ElementsAre("a", "b", "c"));
  ASSERT_EQ(app.selectedElements().size(), 2u);
  EXPECT_EQ(app.selectedElements()[0].id(), "a");
  EXPECT_EQ(app.selectedElements()[1].id(), "b");
  EXPECT_TRUE(app.canUndo());
}

TEST(EditorAppGroupTest, GroupsAndUngroupsIndentedGroups) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(std::string(kIndentedGroups)));
  app.setSelection(std::vector<svg::SVGElement>{*app.document().document().querySelector("#a"),
                                                *app.document().document().querySelector("#b")});

  ASSERT_TRUE(app.groupSelection());
  ASSERT_TRUE(app.flushFrame());
  EXPECT_THAT(TagOf(app, "svg > g > #a > rect"), ::testing::Optional(::testing::Eq("rect")));
  EXPECT_THAT(TagOf(app, "svg > g > #b > circle"), ::testing::Optional(::testing::Eq("circle")));

  ASSERT_TRUE(app.ungroupSelection());
  ASSERT_TRUE(app.flushFrame());
  EXPECT_THAT(ChildIds(app), ::testing::ElementsAre("a", "b", "c"));
  EXPECT_THAT(TagOf(app, "svg > #a > rect"), ::testing::Optional(::testing::Eq("rect")));
  EXPECT_THAT(TagOf(app, "svg > #b > circle"), ::testing::Optional(::testing::Eq("circle")));
}

TEST(EditorAppGroupTest, RefusesNonAdjacentSelectionAndAttributedUngroup) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(std::string(kThreeRects)));
  const auto r1 = app.document().document().querySelector("#r1");
  const auto r3 = app.document().document().querySelector("#r3");
  ASSERT_TRUE(r1.has_value());
  ASSERT_TRUE(r3.has_value());
  app.setSelection(std::vector<svg::SVGElement>{*r1, *r3});
  EXPECT_FALSE(app.groupSelectionAvailability().canApply);
  EXPECT_FALSE(app.groupSelection());

  ASSERT_TRUE(app.loadFromString(R"svg(<svg xmlns="http://www.w3.org/2000/svg">
    <g transform="translate(2 3)"><rect/></g>
  </svg>)svg"));
  app.setSelection(*app.document().document().svgElement().firstChild());
  EXPECT_FALSE(app.ungroupSelectionAvailability().canApply);
  EXPECT_FALSE(app.ungroupSelection());
}

TEST(EditorAppGroupTest, GroupSelectionRemainsInsideIsolatedScope) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(
      R"(<svg xmlns="http://www.w3.org/2000/svg"><g id="scope"><rect id="a"/><circle id="b"/></g></svg>)"));
  const svg::SVGElement scope = *app.document().document().querySelector("#scope");
  ASSERT_TRUE(app.enterGroupEdit(scope));
  const svg::SVGElement a = *app.document().document().querySelector("#a");
  const svg::SVGElement b = *app.document().document().querySelector("#b");
  app.setSelection(std::vector<svg::SVGElement>{a, b});

  ASSERT_TRUE(app.groupSelection());
  ASSERT_TRUE(app.flushFrame());
  ASSERT_EQ(app.selectedElements().size(), 1u);
  EXPECT_EQ(app.selectedElements().front().tryType(), svg::ElementType::G);
  EXPECT_EQ(app.selectedElements().front().parentElement(), scope);
  EXPECT_EQ(app.editingScope(), scope);
}

TEST(EditorAppReorderTest, NoOpWhenAlreadyAtExtreme) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(std::string(kThreeRects)));
  SelectById(app, "r3");
  EXPECT_FALSE(app.reorderSelectedElement(EditorApp::ZOrder::BringForward));
  EXPECT_FALSE(app.reorderSelectedElement(EditorApp::ZOrder::BringToFront));
  SelectById(app, "r1");
  EXPECT_FALSE(app.reorderSelectedElement(EditorApp::ZOrder::SendBackward));
  EXPECT_FALSE(app.reorderSelectedElement(EditorApp::ZOrder::SendToBack));
  // No command was queued by the no-op reorders, so the DOM is untouched (and
  // there is nothing to flush).
  EXPECT_THAT(ChildIds(app), ::testing::ElementsAre("r1", "r2", "r3"));
}

TEST(EditorAppReorderTest, NoOpWithoutSingleSelection) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(std::string(kThreeRects)));
  app.setSelection(std::nullopt);
  EXPECT_FALSE(app.reorderSelectedElement(EditorApp::ZOrder::BringForward));
}

TEST(EditorAppReorderTest, NoOpWhenElementLocked) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(std::string(kThreeRects)));
  {
    const std::optional<svg::SVGElement> r1 = app.document().document().querySelector("#r1");
    ASSERT_TRUE(r1.has_value());
    app.setElementLocked(*r1, true);
  }
  ASSERT_TRUE(app.flushFrame());

  SelectById(app, "r1");
  EXPECT_FALSE(app.reorderSelectedElement(EditorApp::ZOrder::BringToFront))
      << "a locked element must not reorder";
  EXPECT_THAT(ChildIds(app), ::testing::ElementsAre("r1", "r2", "r3"));
}

TEST(EditorAppReorderTest, DirectReorderRejectsRootSelfCrossParentAndCurrentPosition) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(R"svg(<svg xmlns="http://www.w3.org/2000/svg">
    <g id="group"><rect id="child" width="10" height="10"/></g>
    <rect id="sibling" x="20" width="10" height="10"/>
  </svg>)svg"));

  svg::SVGElement root = app.document().document().svgElement();
  auto group = app.document().document().querySelector("#group");
  auto child = app.document().document().querySelector("#child");
  auto sibling = app.document().document().querySelector("#sibling");
  ASSERT_TRUE(group.has_value());
  ASSERT_TRUE(child.has_value());
  ASSERT_TRUE(sibling.has_value());

  EXPECT_FALSE(app.reorderElementBeforeSibling(root, std::nullopt));
  EXPECT_FALSE(app.reorderElementBeforeSibling(*child, *child));
  EXPECT_FALSE(app.reorderElementBeforeSibling(*child, *sibling));
  EXPECT_FALSE(app.reorderElementBeforeSibling(*group, *sibling));
  EXPECT_FALSE(app.flushFrame());
}

void CollectFlatIds(const svg::SVGElement& el, std::vector<std::string>& out) {
  if (const std::optional<RcString> id = el.getAttribute("id"); id.has_value()) {
    out.push_back(std::string(id->str()));
  }
  for (auto c = el.firstChild(); c.has_value(); c = c->nextSibling()) {
    CollectFlatIds(*c, out);
  }
}

// Depth-first (paint order) list of every id in the document.
std::vector<std::string> FlatIds(EditorApp& app) {
  std::vector<std::string> out;
  CollectFlatIds(app.document().document().svgElement(), out);
  return out;
}

std::optional<std::string> ParentIdOf(EditorApp& app, std::string_view id) {
  const std::optional<svg::SVGElement> el =
      app.document().document().querySelector("#" + std::string(id));
  if (!el.has_value()) {
    return std::nullopt;
  }
  const std::optional<svg::SVGElement> parent = el->parentElement();
  if (!parent.has_value()) {
    return std::nullopt;
  }
  const std::optional<RcString> pid = parent->getAttribute("id");
  return pid.has_value() ? std::optional<std::string>(std::string(pid->str()))
                         : std::optional<std::string>("<svg>");
}

// Two structural groups, no transforms/paint on the groups themselves.
constexpr std::string_view kNestedGroups =
    R"(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
         <g id="gA"><rect id="a1" width="10" height="10"/><rect id="a2" width="10" height="10"/></g>
         <g id="gB"><rect id="b1" width="10" height="10"/><rect id="b2" width="10" height="10"/></g>
       </svg>)";

TEST(EditorAppReorderTest, BringToFrontLiftsNestedLeafToDocumentFront) {
  // a2 is the last child of gA, so a naive within-group swap is a no-op and the
  // element stays behind gB. Tree-aware Bring to Front lifts it out to the
  // document root so it paints in front of everything ("does what it says").
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(std::string(kNestedGroups)));
  SelectById(app, "a2");
  EXPECT_TRUE(app.reorderSelectedElement(EditorApp::ZOrder::BringToFront));
  ASSERT_TRUE(app.flushFrame());
  EXPECT_THAT(FlatIds(app), ::testing::ElementsAre("gA", "a1", "gB", "b1", "b2", "a2"));
  EXPECT_EQ(ParentIdOf(app, "a2"), std::optional<std::string>("<svg>"));
}

TEST(EditorAppReorderTest, BringToFrontKeepsGroupWhenAnimationLookupIsExhausted) {
  std::string source = "<svg xmlns='http://www.w3.org/2000/svg' width='100' height='100'>";
  for (int i = 0; i < 1500; ++i) {
    source += "<set href='#missing' attributeName='opacity' to='1'/>";
  }
  source +=
      "<g id='group'><set attributeName='opacity' to='0.5'/>"
      "<rect id='child' width='10' height='10'/></g>"
      "<rect id='front' x='20' width='10' height='10'/></svg>";
  EditorApp app;
  ASSERT_EQ(app.loadFromString(source), true);
  SelectById(app, "child");
  app.reorderSelectedElement(EditorApp::ZOrder::BringToFront);
  app.flushFrame();
  EXPECT_THAT(ParentIdOf(app, "child"), ::testing::Optional(std::string("group")));
}

TEST(EditorAppReorderTest, SendToBackLiftsNestedLeafToDocumentBack) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(std::string(kNestedGroups)));
  SelectById(app, "b1");
  EXPECT_TRUE(app.reorderSelectedElement(EditorApp::ZOrder::SendToBack));
  ASSERT_TRUE(app.flushFrame());
  EXPECT_THAT(FlatIds(app), ::testing::ElementsAre("b1", "gA", "a1", "a2", "gB", "b2"));
  EXPECT_EQ(ParentIdOf(app, "b1"), std::optional<std::string>("<svg>"));
}

TEST(EditorAppReorderTest, SendToBackKeepsChildInGroupReferencedByQuotedUrl) {
  // A quoted `url('#gB')` reference makes gB's child list observable elsewhere, so b1 must stay
  // inside gB instead of being lifted to the root.
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
         <g id="gA"><rect id="a1" width="10" height="10"/></g>
         <g id="gB"><rect id="b1" width="10" height="10"/><rect id="b2" width="10" height="10"/></g>
         <rect id="ref" width="10" height="10" data-ref="url('#gB')"/>
       </svg>)svg"));
  SelectById(app, "b1");
  app.reorderSelectedElement(EditorApp::ZOrder::SendToBack);
  app.flushFrame();
  EXPECT_THAT(ParentIdOf(app, "b1"), ::testing::Optional(std::string("gB")));
}

TEST(EditorAppReorderTest, SendToBackKeepsChildInGroupReferencedByInlineStyle) {
  // A real `url(#gB)` declaration in an inline style is a reference, so b1 stays inside gB.
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
         <g id="gA"><rect id="a1" width="10" height="10"/></g>
         <g id="gB"><rect id="b1" width="10" height="10"/><rect id="b2" width="10" height="10"/></g>
         <rect id="ref" width="10" height="10" style="fill: url(#gB)"/>
       </svg>)svg"));
  SelectById(app, "b1");
  app.reorderSelectedElement(EditorApp::ZOrder::SendToBack);
  app.flushFrame();
  EXPECT_THAT(ParentIdOf(app, "b1"), ::testing::Optional(std::string("gB")));
}

TEST(EditorAppReorderTest, SendToBackKeepsChildInGroupReferencedByEscapedUrl) {
  // `url(\23 gB)` is `url(#gB)` with the `#` escaped; it still references gB.
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
         <g id="gA"><rect id="a1" width="10" height="10"/></g>
         <g id="gB"><rect id="b1" width="10" height="10"/><rect id="b2" width="10" height="10"/></g>
         <rect id="ref" width="10" height="10" data-ref="url(\23 gB)"/>
       </svg>)svg"));
  SelectById(app, "b1");
  app.reorderSelectedElement(EditorApp::ZOrder::SendToBack);
  app.flushFrame();
  EXPECT_THAT(ParentIdOf(app, "b1"), ::testing::Optional(std::string("gB")));
}

TEST(EditorAppReorderTest, ArrangeKeepsChildInGroupThatAnAnimationNames) {
  for (const auto& [id, order] : {std::pair("b1", EditorApp::ZOrder::SendToBack),
                                  std::pair("a1", EditorApp::ZOrder::BringToFront)}) {
    SCOPED_TRACE(id);
    EditorApp app;
    ASSERT_THAT(app.loadFromString(
                    R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
         <g id="gA"><rect id="a0" width="10" height="10"/><rect id="a1" width="10" height="10"/></g>
         <g id="gB"><rect id="b1" width="10" height="10"/><rect id="b2" width="10" height="10"/></g>
         <defs><use><animate attributeName="href" values="#gA;#gB"/></use></defs>
       </svg>)svg"),
                ::testing::IsTrue());
    const std::optional<std::string> parent = ParentIdOf(app, id);
    ASSERT_THAT(parent, ::testing::Ne(std::nullopt));
    SelectById(app, id);
    app.reorderSelectedElement(order);
    app.flushFrame();
    EXPECT_THAT(ParentIdOf(app, id), ::testing::Eq(parent));
  }
}

TEST(EditorAppReorderTest, SendToBackLiftsChildWhenGroupIdAppearsOnlyInInlineStyleText) {
  // `#gB` inside an inline-style string or comment is not a reference, so b1 may leave gB.
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
         <g id="gA"><rect id="a1" width="10" height="10"/></g>
         <g id="gB"><rect id="b1" width="10" height="10"/><rect id="b2" width="10" height="10"/></g>
         <rect id="ref" width="10" height="10" style="--note: 'url(#gB)'; /* url(#gB) */"/>
       </svg>)svg"));
  SelectById(app, "b1");
  app.reorderSelectedElement(EditorApp::ZOrder::SendToBack);
  app.flushFrame();
  EXPECT_THAT(ParentIdOf(app, "b1"), ::testing::Optional(std::string("<svg>")));
}

TEST(EditorAppReorderTest, TreeAwareArrangeIsNoOpAtDocumentExtremes) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(std::string(kNestedGroups)));
  // b2 already paints last in the whole document; a1 already paints first.
  SelectById(app, "b2");
  EXPECT_FALSE(app.reorderSelectedElement(EditorApp::ZOrder::BringToFront));
  SelectById(app, "a1");
  EXPECT_FALSE(app.reorderSelectedElement(EditorApp::ZOrder::SendToBack));
  EXPECT_FALSE(app.flushFrame()) << "no move was queued";
  EXPECT_THAT(FlatIds(app), ::testing::ElementsAre("gA", "a1", "a2", "gB", "b1", "b2"));
}

TEST(EditorAppReorderTest, BringToFrontDoesNotLiftAcrossANonStructuralGroup) {
  // gA carries a transform, so lifting a child out would drop inherited state.
  // The move must fall back to a within-group reorder (never a silent visual
  // change): a1 fronts within gA and stays parented to gA.
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
           <g id="gA" transform="translate(5,5)"><rect id="a1" width="10" height="10"/><rect id="a2" width="10" height="10"/></g>
           <g id="gB"><rect id="b1" width="10" height="10"/></g>
         </svg>)svg"));
  SelectById(app, "a1");
  EXPECT_TRUE(app.reorderSelectedElement(EditorApp::ZOrder::BringToFront));
  ASSERT_TRUE(app.flushFrame());
  EXPECT_EQ(ParentIdOf(app, "a1"), std::optional<std::string>("gA"))
      << "a child of a transformed group must not be lifted out";
  EXPECT_THAT(FlatIds(app), ::testing::ElementsAre("gA", "a2", "a1", "gB", "b1"));
}

std::optional<std::string> AttrOf(EditorApp& app, std::string_view id, const char* attr) {
  const std::optional<svg::SVGElement> el =
      app.document().document().querySelector("#" + std::string(id));
  if (!el.has_value()) {
    return std::nullopt;
  }
  const std::optional<RcString> value = el->getAttribute(attr);
  return value.has_value() ? std::optional<std::string>(std::string(value->str())) : std::nullopt;
}

constexpr std::string_view kGradientDoc =
    R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
         <defs><linearGradient id="grad"><stop offset="0" stop-color="red"/></linearGradient></defs>
         <rect id="r" x="0" y="0" width="50" height="50" fill="url(#grad)"
               style="stroke:url(#grad)"/>
         <use id="u" href="#r"/>
       </svg>)svg";

TEST(EditorAppRenameTest, RenameRepointsUrlAndStyleReferences) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(std::string(kGradientDoc)));
  SelectById(app, "grad");
  EXPECT_TRUE(app.renameSelectedElement("g2"));
  ASSERT_TRUE(app.flushFrame());

  EXPECT_TRUE(app.document().document().querySelector("#g2").has_value());
  EXPECT_FALSE(app.document().document().querySelector("#grad").has_value());
  // Both the presentation attribute and the inline style reference are repointed.
  EXPECT_EQ(AttrOf(app, "r", "fill"), "url(#g2)");
  EXPECT_EQ(AttrOf(app, "r", "style"), "stroke:url(#g2)");
}

TEST(EditorAppRenameTest, RenameRepointsHrefReference) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(std::string(kGradientDoc)));
  SelectById(app, "r");
  EXPECT_TRUE(app.renameSelectedElement("rect2"));
  ASSERT_TRUE(app.flushFrame());

  EXPECT_TRUE(app.document().document().querySelector("#rect2").has_value());
  EXPECT_EQ(AttrOf(app, "u", "href"), "#rect2");
}

TEST(EditorAppRenameTest, RenameRepointsPercentEncodedReferences) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(R"svg(<svg xmlns="http://www.w3.org/2000/svg">
      <linearGradient id="a b"/>
      <linearGradient id="derived" href=" #a%20b "/>
      <rect id="r" fill="url(#a%20b)" stroke="url(' #a%20b ')" width="10" height="10"/>
      <rect id="other" fill="url(#a%2520b)" width="10" height="10"/></svg>)svg"));
  const auto gradient = app.document().document().querySelector("linearGradient");
  ASSERT_THAT(gradient, testing::Ne(std::nullopt));
  app.setSelection(*gradient);
  EXPECT_TRUE(app.renameSelectedElement("g2"));
  ASSERT_TRUE(app.flushFrame());

  EXPECT_THAT(AttrOf(app, "derived", "href"), testing::Optional(testing::StrEq(" #g2 ")));
  EXPECT_THAT(AttrOf(app, "r", "fill"), testing::Optional(testing::StrEq("url(#g2)")));
  EXPECT_THAT(AttrOf(app, "r", "stroke"), testing::Optional(testing::StrEq("url('#g2')")));
  EXPECT_THAT(AttrOf(app, "other", "fill"), testing::Optional(testing::StrEq("url(#a%2520b)")));
}

TEST(EditorAppRenameTest, RenameToAnIdWithAnEscapeKeepsReferencesResolving) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(R"svg(<svg xmlns="http://www.w3.org/2000/svg">
      <linearGradient id="g"/>
      <linearGradient id="derived" href="#g"/>
      <rect id="r" fill="url(#g)" stroke="url('#g')" width="10" height="10"/></svg>)svg"));
  SelectById(app, "g");
  EXPECT_TRUE(app.renameSelectedElement("a%20b"));
  ASSERT_TRUE(app.flushFrame());

  EXPECT_THAT(AttrOf(app, "derived", "href"), testing::Optional(testing::StrEq("#a%2520b")));
  EXPECT_THAT(AttrOf(app, "r", "fill"), testing::Optional(testing::StrEq("url(#a%2520b)")));
  EXPECT_THAT(AttrOf(app, "r", "stroke"), testing::Optional(testing::StrEq("url('#a%2520b')")));

  // Every reference still names the gradient, so another rename finds all of them.
  EXPECT_TRUE(app.renameSelectedElement("g2"));
  ASSERT_TRUE(app.flushFrame());
  EXPECT_THAT(AttrOf(app, "derived", "href"), testing::Optional(testing::StrEq("#g2")));
  EXPECT_THAT(AttrOf(app, "r", "fill"), testing::Optional(testing::StrEq("url(#g2)")));
  EXPECT_THAT(AttrOf(app, "r", "stroke"), testing::Optional(testing::StrEq("url('#g2')")));
}

TEST(EditorAppRenameTest, RenameRepointsXlinkHrefAndKeepsItsPrefix) {
  constexpr std::string_view kXlinkDoc =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg"
                 xmlns:xlink="http://www.w3.org/1999/xlink"
                 width="100" height="100">
         <rect id="r" x="0" y="0" width="50" height="50"/>
         <use id="legacy" xlink:href="#r"/>
         <use id="both" href="#r" xlink:href="#r"/>
       </svg>)svg";

  EditorApp app;
  ASSERT_TRUE(app.loadFromString(std::string(kXlinkDoc)));
  SelectById(app, "r");
  EXPECT_TRUE(app.renameSelectedElement("rect2"));
  ASSERT_TRUE(app.flushFrame());

  const xml::XMLQualifiedNameRef xlinkHref("xlink", "href");
  const std::optional<svg::SVGElement> legacy = app.document().document().querySelector("#legacy");
  ASSERT_THAT(legacy, ::testing::Optional(::testing::_));
  EXPECT_THAT(legacy->getAttribute(xlinkHref), ::testing::Optional(RcString("#rect2")));
  EXPECT_THAT(legacy->getAttribute("href"), ::testing::Eq(std::nullopt))
      << "the rewrite must not add an unprefixed href";

  const std::optional<svg::SVGElement> both = app.document().document().querySelector("#both");
  ASSERT_THAT(both, ::testing::Optional(::testing::_));
  EXPECT_THAT(both->getAttribute("href"), ::testing::Optional(RcString("#rect2")));
  EXPECT_THAT(both->getAttribute(xlinkHref), ::testing::Optional(RcString("#rect2")));

  const std::string_view source = app.document().document().source();
  EXPECT_THAT(std::string(source),
              ::testing::HasSubstr(R"(<use id="legacy" xlink:href="#rect2"/>)"));
  EXPECT_THAT(std::string(source),
              ::testing::HasSubstr(R"(<use id="both" href="#rect2" xlink:href="#rect2"/>)"));
}

TEST(EditorAppRenameTest, RenameUndoRedoRestoresXlinkHrefSource) {
  constexpr std::string_view kXlinkDoc =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg"
                 xmlns:xlink="http://www.w3.org/1999/xlink"
                 width="100" height="100">
         <rect id="r" x="0" y="0" width="50" height="50"/>
         <use id="legacy" xlink:href="#r"/>
       </svg>)svg";

  EditorApp app;
  ASSERT_TRUE(app.loadFromString(std::string(kXlinkDoc)));
  SelectById(app, "r");
  EXPECT_TRUE(app.renameSelectedElement("rect2"));
  ASSERT_TRUE(app.flushFrame());
  const std::string renamed(app.document().document().source());
  ASSERT_THAT(renamed, ::testing::HasSubstr(R"(<use id="legacy" xlink:href="#rect2"/>)"));

  app.undo();
  ASSERT_TRUE(app.flushFrame());
  EXPECT_THAT(std::string(app.document().document().source()), ::testing::Eq(kXlinkDoc));

  app.redo();
  ASSERT_TRUE(app.flushFrame());
  EXPECT_THAT(std::string(app.document().document().source()), ::testing::Eq(renamed));
}

// Only `href` (with or without a prefix) holds a bare `#id` reference. Elsewhere a whole value of
// `#abc` is a hex color or foreign data, even when an element has the id `abc`.
TEST(EditorAppRenameTest, RenameRepointsWholeValueIdOnlyInHrefAttributes) {
  constexpr std::string_view kHashValuesDoc =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg"
                 xmlns:xlink="http://www.w3.org/1999/xlink"
                 xmlns:inkscape="http://www.inkscape.org/namespaces/inkscape"
                 width="100" height="100">
         <rect id="abc" x="0" y="0" width="50" height="50"/>
         <rect id="swatch" width="10" height="10" fill="#abc" inkscape:label="#abc"
               data-note="#abc"/>
         <use id="u" href="#abc" xlink:href="#abc"/>
       </svg>)svg";

  EditorApp app;
  ASSERT_TRUE(app.loadFromString(std::string(kHashValuesDoc)));
  SelectById(app, "abc");
  EXPECT_TRUE(app.renameSelectedElement("box"));
  ASSERT_TRUE(app.flushFrame());

  const std::optional<svg::SVGElement> swatch = app.document().document().querySelector("#swatch");
  ASSERT_THAT(swatch, ::testing::Optional(::testing::_));
  EXPECT_THAT(swatch->getAttribute("fill"), ::testing::Optional(RcString("#abc")));
  EXPECT_THAT(swatch->getAttribute(xml::XMLQualifiedNameRef("inkscape", "label")),
              ::testing::Optional(RcString("#abc")));
  EXPECT_THAT(swatch->getAttribute("data-note"), ::testing::Optional(RcString("#abc")));

  const std::optional<svg::SVGElement> use = app.document().document().querySelector("#u");
  ASSERT_THAT(use, ::testing::Optional(::testing::_));
  EXPECT_THAT(use->getAttribute("href"), ::testing::Optional(RcString("#box")));
  EXPECT_THAT(use->getAttribute(xml::XMLQualifiedNameRef("xlink", "href")),
              ::testing::Optional(RcString("#box")));
}

TEST(EditorAppRenameTest, RenameLeavesExternalDocumentReferencesUntouched) {
  constexpr std::string_view kExternalDoc =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
         <rect id="r" x="0" y="0" width="50" height="50"/>
         <use id="u" href="other.svg#r"/>
         <rect id="f" width="10" height="10" fill="url(other.svg#r)"/>
       </svg>)svg";

  EditorApp app;
  ASSERT_TRUE(app.loadFromString(std::string(kExternalDoc)));
  SelectById(app, "r");
  EXPECT_TRUE(app.renameSelectedElement("rect2"));
  ASSERT_TRUE(app.flushFrame());

  EXPECT_THAT(AttrOf(app, "u", "href"), ::testing::Optional(std::string("other.svg#r")));
  EXPECT_THAT(AttrOf(app, "f", "fill"), ::testing::Optional(std::string("url(other.svg#r)")));
}

TEST(EditorAppRenameTest, RenameRepointsFallbackAndRepeatedUrlReferences) {
  constexpr std::string_view kRepeatedDoc =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
         <defs><linearGradient id="grad"/></defs>
         <rect id="r" x="0" y="0" width="50" height="50" fill="url(#grad) red"
               data-refs="url(#grad) url('#grad')"/>
       </svg>)svg";

  EditorApp app;
  ASSERT_TRUE(app.loadFromString(std::string(kRepeatedDoc)));
  SelectById(app, "grad");
  EXPECT_TRUE(app.renameSelectedElement("g2"));
  ASSERT_TRUE(app.flushFrame());

  EXPECT_THAT(AttrOf(app, "r", "fill"), ::testing::Optional(std::string("url(#g2) red")));
  EXPECT_THAT(AttrOf(app, "r", "data-refs"),
              ::testing::Optional(std::string("url(#g2) url('#g2')")));
}

// `#grad` appears both as a standalone id selector (must repoint) and as the
// prefix of `#gradient` (must NOT repoint - different, longer token).
constexpr std::string_view kStyleSelectorDoc =
    R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
         <style>#grad { fill: red }
#gradient { fill: blue }</style>
         <rect id="grad" x="0" y="0" width="50" height="50"/>
       </svg>)svg";

std::optional<std::string> StyleTextOf(EditorApp& app) {
  const std::optional<svg::SVGElement> styleElement =
      app.document().document().querySelector("style");
  if (!styleElement.has_value() || !styleElement->isa<svg::SVGStyleElement>()) {
    return std::nullopt;
  }
  return std::string(styleElement->cast<svg::SVGStyleElement>().textContent().str());
}

TEST(EditorAppRenameTest, RenameDoesNotRemoveChildElementsOfStyleBlock) {
  constexpr std::string_view kSource =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100"><style>#grad{fill:red}</style><rect id="grad" width="50" height="50"/></svg>)svg";
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(std::string(kSource)));
  // The parser refuses a `<style>` with child elements, but scripts can add one.
  svg::SVGDocument& document = app.document().document();
  document.querySelector("style")->appendChild(svg::SVGTitleElement::Create(document));
  const std::string source(document.source());
  SelectById(app, "grad");

  EXPECT_FALSE(app.renameSelectedElement("g2"));
  (void)app.flushFrame();

  EXPECT_THAT(app.document().document().source(), ::testing::Eq(source));
  EXPECT_THAT(app.document().document().querySelector("style > title"),
              ::testing::Ne(std::nullopt));
}

TEST(EditorAppRenameTest, RenameIgnoresTextInChildElementsOfStyleBlock) {
  constexpr std::string_view kSource =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100"><style>rect{fill:red}</style><rect id="grad" width="50" height="50"/></svg>)svg";
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(std::string(kSource)));
  svg::SVGDocument& document = app.document().document();
  svg::SVGTitleElement title = svg::SVGTitleElement::Create(document);
  document.querySelector("style")->appendChild(title);
  EXPECT_THAT(title.setTextContent("#grad{}"), Succeeds());
  SelectById(app, "grad");

  EXPECT_TRUE(app.renameSelectedElement("g2"));
  ASSERT_TRUE(app.flushFrame());

  EXPECT_THAT(app.document().document().querySelector("#g2"), ::testing::Ne(std::nullopt));
}

TEST(EditorAppRenameTest, RenameRepointsStyleBlockIdSelector) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(std::string(kStyleSelectorDoc)));
  // Sanity: the original stylesheet text is readable before the rename.
  EXPECT_THAT(StyleTextOf(app),
              ::testing::Optional(std::string("#grad { fill: red }\n#gradient { fill: blue }")));
  SelectById(app, "grad");
  EXPECT_TRUE(app.renameSelectedElement("g2"));
  ASSERT_TRUE(app.flushFrame());

  EXPECT_TRUE(app.document().document().querySelector("#g2").has_value());
  // The `#grad` id selector inside <style> is repointed to `#g2`, while the
  // longer `#gradient` token is left untouched (boundary-correct rewrite). The
  // whole text is asserted exactly so any stale `#grad` selector trips.
  EXPECT_THAT(StyleTextOf(app),
              ::testing::Optional(std::string("#g2 { fill: red }\n#gradient { fill: blue }")));
}

// Renaming an element whose id is also a valid hex color (`abc`) must only
// repoint id *selectors* - `#abc` color literals inside declaration blocks,
// comments, and strings are unrelated CSS and must survive untouched.
// `url(#abc)` references inside declarations DO repoint (they reference the
// element).
TEST(EditorAppRenameTest, RenameLeavesHexColorLiteralsAndCommentsUntouched) {
  constexpr std::string_view kHexColorDoc =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
         <style>#abc { fill: red }
.swatch { fill: #abc; stroke: #abc }
/* #abc historical note */
.badge { content: "#abc"; clip-path: url(#abc) }
@media (min-width: 10px) { #abc { opacity: 0.5 } }</style>
         <rect id="abc" x="0" y="0" width="50" height="50"/>
       </svg>)svg";

  EditorApp app;
  ASSERT_TRUE(app.loadFromString(std::string(kHexColorDoc)));
  SelectById(app, "abc");
  EXPECT_TRUE(app.renameSelectedElement("brandBox"));
  ASSERT_TRUE(app.flushFrame());

  EXPECT_THAT(StyleTextOf(app), ::testing::Optional(std::string(
                                    R"css(#brandBox { fill: red }
.swatch { fill: #abc; stroke: #abc }
/* #abc historical note */
.badge { content: "#abc"; clip-path: url(#brandBox) }
@media (min-width: 10px) { #brandBox { opacity: 0.5 } })css")));
}

TEST(EditorAppRenameTest, RenameLeavesEscapedQuotedCssAndUnclosedCommentsUntouched) {
  constexpr std::string_view kCssStringDoc =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
         <style>#target { fill: red }
.badge { content: "#target \"literal\""; clip-path: url(#target); marker: url(#targeted) }
@supports (display: grid) { #target { opacity: 0.5 } }
/* #target unfinished comment</style>
         <rect id="target" x="0" y="0" width="50" height="50"/>
       </svg>)svg";

  EditorApp app;
  ASSERT_TRUE(app.loadFromString(std::string(kCssStringDoc)));
  SelectById(app, "target");
  EXPECT_TRUE(app.renameSelectedElement("renamed"));
  ASSERT_TRUE(app.flushFrame());

  EXPECT_THAT(StyleTextOf(app), ::testing::Optional(std::string(
                                    R"css(#renamed { fill: red }
.badge { content: "#target \"literal\""; clip-path: url(#renamed); marker: url(#targeted) }
@supports (display: grid) { #renamed { opacity: 0.5 } }
/* #target unfinished comment)css")));
}

TEST(EditorAppRenameTest, RenameRepointsQuotedUrlReferences) {
  constexpr std::string_view kQuotedDoc =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
         <style>.a { fill: url("#grad") }
.b { fill: url( '#grad' ) }
.c { fill: url("#grad-a") }</style>
         <defs><linearGradient id="grad"/></defs>
         <rect id="r" x="0" y="0" width="50" height="50" fill="url('#grad')"
               stroke="url( &quot;#grad&quot; )" style='stroke:url("#grad")'
               data-refs="url('#grad-a') url('#grad&quot;) url(&quot;#grad')"/>
       </svg>)svg";

  EditorApp app;
  ASSERT_TRUE(app.loadFromString(std::string(kQuotedDoc)));
  SelectById(app, "grad");
  EXPECT_TRUE(app.renameSelectedElement("g2"));
  ASSERT_TRUE(app.flushFrame());

  EXPECT_THAT(AttrOf(app, "r", "fill"), ::testing::Optional(std::string("url('#g2')")));
  EXPECT_THAT(AttrOf(app, "r", "stroke"), ::testing::Optional(std::string("url( \"#g2\" )")));
  EXPECT_THAT(AttrOf(app, "r", "style"), ::testing::Optional(std::string("stroke:url(\"#g2\")")));
  // Longer ids and mismatched quotes are not references to `grad`.
  EXPECT_THAT(AttrOf(app, "r", "data-refs"),
              ::testing::Optional(std::string("url('#grad-a') url('#grad\") url(\"#grad')")));
  EXPECT_THAT(StyleTextOf(app), ::testing::Optional(std::string(
                                    R"css(.a { fill: url("#g2") }
.b { fill: url( '#g2' ) }
.c { fill: url("#grad-a") })css")));
}

// CSS strings and comments are not references: only the real `url(...)` values repoint.
TEST(EditorAppRenameTest, RenameLeavesInlineStyleStringContentsUntouched) {
  constexpr std::string_view kStringDoc =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
         <defs><linearGradient id="grad"/></defs>
         <rect id="r" width="50" height="50" fill="url(#grad)"
               style="--caption: &quot;url('#grad') url(#grad)&quot;; content: 'url(#grad)'; stroke: url('#grad')"/>
       </svg>)svg";

  EditorApp app;
  ASSERT_TRUE(app.loadFromString(std::string(kStringDoc)));
  SelectById(app, "grad");
  EXPECT_TRUE(app.renameSelectedElement("g2"));
  ASSERT_TRUE(app.flushFrame());

  EXPECT_THAT(AttrOf(app, "r", "fill"), ::testing::Optional(std::string("url(#g2)")));
  EXPECT_THAT(AttrOf(app, "r", "style"),
              ::testing::Optional(
                  std::string("--caption: \"url('#grad') url(#grad)\"; content: 'url(#grad)'; "
                              "stroke: url('#g2')")));
}

TEST(EditorAppRenameTest, RenameLeavesInlineStyleCommentsUntouched) {
  constexpr std::string_view kCommentDoc =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
         <defs><linearGradient id="grad"/></defs>
         <rect id="r" width="50" height="50"
               style="/* url(#grad) url('#grad') */ fill: url(#grad) /* url(#grad) */"/>
       </svg>)svg";

  EditorApp app;
  ASSERT_TRUE(app.loadFromString(std::string(kCommentDoc)));
  SelectById(app, "grad");
  EXPECT_TRUE(app.renameSelectedElement("g2"));
  ASSERT_TRUE(app.flushFrame());

  EXPECT_THAT(AttrOf(app, "r", "style"),
              ::testing::Optional(
                  std::string("/* url(#grad) url('#grad') */ fill: url(#g2) /* url(#grad) */")));
}

TEST(EditorAppRenameTest, RenameLeavesInlineStyleHexColorUntouched) {
  constexpr std::string_view kHexDoc =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
         <rect id="abc" width="50" height="50"/>
         <rect id="r" width="10" height="10" style="fill: #abc; stroke: url(#abc)"/>
       </svg>)svg";

  EditorApp app;
  ASSERT_TRUE(app.loadFromString(std::string(kHexDoc)));
  SelectById(app, "abc");
  EXPECT_TRUE(app.renameSelectedElement("box"));
  ASSERT_TRUE(app.flushFrame());

  EXPECT_THAT(AttrOf(app, "r", "style"),
              ::testing::Optional(std::string("fill: #abc; stroke: url(#box)")));
}

TEST(EditorAppRenameTest, RenameLeavesInlineStyleStringWithEscapedQuoteUntouched) {
  constexpr std::string_view kEscapedDoc =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
         <defs><linearGradient id="grad"/></defs>
         <rect id="r" width="10" height="10"
               style="--a: &quot;x\&quot; url(#grad)&quot;; fill: url(#grad)"/>
       </svg>)svg";

  EditorApp app;
  ASSERT_TRUE(app.loadFromString(std::string(kEscapedDoc)));
  SelectById(app, "grad");
  EXPECT_TRUE(app.renameSelectedElement("g2"));
  ASSERT_TRUE(app.flushFrame());

  EXPECT_THAT(AttrOf(app, "r", "style"),
              ::testing::Optional(std::string(R"css(--a: "x\" url(#grad)"; fill: url(#g2))css")));
}

TEST(EditorAppRenameTest, RenameLeavesUnterminatedInlineStyleStringUntouched) {
  constexpr std::string_view kUnterminatedDoc =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
         <defs><linearGradient id="grad"/></defs>
         <rect id="r" width="10" height="10" style="--a: 'url(#grad)"/>
       </svg>)svg";

  EditorApp app;
  ASSERT_TRUE(app.loadFromString(std::string(kUnterminatedDoc)));
  SelectById(app, "grad");
  EXPECT_TRUE(app.renameSelectedElement("g2"));
  ASSERT_TRUE(app.flushFrame());

  EXPECT_THAT(AttrOf(app, "r", "style"), ::testing::Optional(std::string("--a: 'url(#grad)")));
}

// Every attribute value is read as CSS tokens, so a prefixed `foo:style` skips comments too.
TEST(EditorAppRenameTest, RenameReadsPrefixedStyleAttributeAsCssTokens) {
  constexpr std::string_view kPrefixedDoc =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" xmlns:foo="https://example.com/foo"
                 width="100" height="100">
         <defs><linearGradient id="grad"/></defs>
         <rect id="r" width="10" height="10" foo:style="fill: url(#grad) /* url(#grad) */"/>
       </svg>)svg";

  EditorApp app;
  ASSERT_TRUE(app.loadFromString(std::string(kPrefixedDoc)));
  SelectById(app, "grad");
  EXPECT_TRUE(app.renameSelectedElement("g2"));
  ASSERT_TRUE(app.flushFrame());

  const std::optional<svg::SVGElement> rect = app.document().document().querySelector("#r");
  ASSERT_THAT(rect, ::testing::Optional(::testing::_));
  EXPECT_THAT(rect->getAttribute(xml::XMLQualifiedNameRef("foo", "style")),
              ::testing::Optional(RcString("fill: url(#g2) /* url(#grad) */")));
}

TEST(EditorAppRenameTest, RenameLeavesStyleElementStringsAndCommentsUntouched) {
  constexpr std::string_view kStyleDoc =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
         <style>.a { --caption: "url('#grad') url(#grad)"; fill: url(#grad) }
/* url(#grad) url('#grad') */
.b { stroke: url('#grad') }</style>
         <defs><linearGradient id="grad"/></defs>
       </svg>)svg";

  EditorApp app;
  ASSERT_TRUE(app.loadFromString(std::string(kStyleDoc)));
  SelectById(app, "grad");
  EXPECT_TRUE(app.renameSelectedElement("g2"));
  ASSERT_TRUE(app.flushFrame());

  EXPECT_THAT(StyleTextOf(app),
              ::testing::Optional(std::string(
                  R"css(.a { --caption: "url('#grad') url(#grad)"; fill: url(#g2) }
/* url(#grad) url('#grad') */
.b { stroke: url('#g2') })css")));
}

// Reference recognition follows the CSS tokenizer: `url(` is case-insensitive, must be a whole
// function name, and a bad or escaped url is decided by CSS syntax rather than by characters.
TEST(EditorAppRenameTest, RenameRecognizesUrlReferencesByCssTokens) {
  constexpr std::string_view kTokenDoc =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
         <defs><linearGradient id="grad"/></defs>
         <rect id="r" width="10" height="10" fill="URL(#grad)" stroke="url(  #grad  )"
               data-prefixed="xurl(#grad)" data-escaped-quote="\'url(#grad)"
               data-escaped-id="url(#gr\61 d)" data-bad="url(#grad x)" data-open="url(#grad"
               style="fill: URL('#grad'); stroke: xurl(#grad)"/>
       </svg>)svg";

  EditorApp app;
  ASSERT_TRUE(app.loadFromString(std::string(kTokenDoc)));
  SelectById(app, "grad");
  EXPECT_TRUE(app.renameSelectedElement("g2"));
  ASSERT_TRUE(app.flushFrame());

  EXPECT_THAT(AttrOf(app, "r", "fill"), ::testing::Optional(std::string("URL(#g2)")));
  EXPECT_THAT(AttrOf(app, "r", "stroke"), ::testing::Optional(std::string("url(  #g2  )")));
  EXPECT_THAT(AttrOf(app, "r", "data-prefixed"), ::testing::Optional(std::string("xurl(#grad)")));
  EXPECT_THAT(AttrOf(app, "r", "data-escaped-quote"),
              ::testing::Optional(std::string("\\'url(#grad)")));
  EXPECT_THAT(AttrOf(app, "r", "data-escaped-id"), ::testing::Optional(std::string("url(#g2)")));
  EXPECT_THAT(AttrOf(app, "r", "data-bad"), ::testing::Optional(std::string("url(#grad x)")));
  EXPECT_THAT(AttrOf(app, "r", "data-open"), ::testing::Optional(std::string("url(#g2")));
  EXPECT_THAT(AttrOf(app, "r", "style"),
              ::testing::Optional(std::string("fill: URL('#g2'); stroke: xurl(#grad)")));
}

/// Outcome of \ref RenameAndRead.
struct RenameResult {
  bool renamed = false;
  std::optional<std::string> style;
  std::optional<std::string> dataX;
};

/// Loads @p svg, renames `#oldId` to @p newId and returns the `<style>` text and the `data-x`
/// attribute of `#r` for byte-exact checks.
RenameResult RenameAndRead(std::string_view svg, std::string_view oldId, std::string_view newId) {
  EditorApp app;
  RenameResult result;
  if (!app.loadFromString(std::string(svg))) {
    return result;
  }
  SelectById(app, oldId);
  result.renamed = app.renameSelectedElement(newId);
  (void)app.flushFrame();
  result.style = StyleTextOf(app);
  result.dataX = AttrOf(app, "r", "data-x");
  return result;
}

TEST(EditorAppRenameTest, RenameKeepsBytesAroundUrlValues) {
  const std::string svg =
      std::string(R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
         <style>.a { fill: url(&#10;#grad&#10;) } .b { fill: u\72l(#grad) }</style>
         <linearGradient id="grad"/>
         <rect id="r" width="10" height="10" data-x=")svg") +
      "\xC3\xA9 url(#grad)\"/>\n</svg>";

  const RenameResult result = RenameAndRead(svg, "grad", "g2");
  EXPECT_THAT(result.renamed, ::testing::IsTrue());
  EXPECT_THAT(result.style, ::testing::Optional(
                                std::string(".a { fill: url(\n#g2\n) } .b { fill: u\\72l(#g2) }")));
  EXPECT_THAT(result.dataX, ::testing::Optional(std::string("\xC3\xA9 url(#g2)")));
}

// XML cannot carry a form feed, so the form-feed case is covered by the tokenizer tests.
TEST(EditorAppRenameTest, RenameKeepsCrLfAndTabBeforeAReference) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
         <linearGradient id="grad"/>
         <rect id="r" width="10" height="10"/>
       </svg>)svg"));
  SelectById(app, "r");
  ASSERT_TRUE(app.setAttributeOnSelection("data-x", "a\r\n\turl(#grad)"));
  ASSERT_TRUE(app.flushFrame());
  SelectById(app, "grad");
  EXPECT_TRUE(app.renameSelectedElement("g2"));
  ASSERT_TRUE(app.flushFrame());

  EXPECT_THAT(AttrOf(app, "r", "data-x"), ::testing::Optional(std::string("a\r\n\turl(#g2)")));
}

TEST(EditorAppRenameTest, RenameRepointsEscapedIdSelector) {
  const RenameResult result = RenameAndRead(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
         <style>#\61 bc { fill: red }</style>
         <rect id="abc" width="10" height="10"/>
       </svg>)svg",
      "abc", "box");
  EXPECT_THAT(result.style, ::testing::Optional(std::string("#box { fill: red }")));
}

TEST(EditorAppRenameTest, RenameExaminesDeclarationsInsideNonGroupAtRules) {
  const RenameResult result = RenameAndRead(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
         <style>@font-face { font-family: f; src: url(#abc); color: #abc }
@media screen { .a { fill: url(#abc) } #abc { fill: red } }
@supports (fill: #abc) { #abc { fill: blue } }</style>
         <rect id="abc" width="10" height="10"/>
       </svg>)svg",
      "abc", "z");
  EXPECT_THAT(result.style, ::testing::Optional(std::string(
                                R"css(@font-face { font-family: f; src: url(#z); color: #abc }
@media screen { .a { fill: url(#z) } #z { fill: red } }
@supports (fill: #abc) { #z { fill: blue } })css")));
}

constexpr std::string_view kEscapingDoc =
    R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
         <style>#grad { fill: red } .a { fill: url(#grad) } .b { fill: url("#grad") } .c { fill: url('#grad') }</style>
         <linearGradient id="grad"/>
       </svg>)svg";

TEST(EditorAppRenameTest, RenameEscapesNewIdThatNeedsCssEscaping) {
  const RenameResult dotted = RenameAndRead(kEscapingDoc, "grad", "a.b");
  EXPECT_THAT(
      dotted.style,
      ::testing::Optional(std::string(
          R"css(#a\.b { fill: red } .a { fill: url(#a.b) } .b { fill: url("#a.b") } .c { fill: url('#a.b') })css")));

  const RenameResult digit = RenameAndRead(kEscapingDoc, "grad", "1a:b");
  EXPECT_THAT(
      digit.style,
      ::testing::Optional(std::string(
          R"css(#\31 a\:b { fill: red } .a { fill: url(#1a:b) } .b { fill: url("#1a:b") } .c { fill: url('#1a:b') })css")));

  const RenameResult quoted = RenameAndRead(kEscapingDoc, "grad", R"(x)y"z\w)");
  EXPECT_THAT(
      quoted.style,
      ::testing::Optional(std::string(
          R"css(#x\)y\"z\\w { fill: red } .a { fill: url(#x\29 y\22 z\5c w) } .b { fill: url("#x)y\"z\\w") } .c { fill: url('#x)y"z\\w') })css")));
}

// A hex escape consumes exactly one following space, so a serialized single-digit id keeps the
// descendant combinator after it, and renaming back restores the original text.
TEST(EditorAppRenameTest, RenameToDigitIdKeepsCombinatorsAndRoundTrips) {
  constexpr std::string_view kStyle = "#abc .x { fill: red } #abc\n.y { fill: blue }";
  for (const std::string_view digitId : {"7", "-7"}) {
    SCOPED_TRACE(digitId);
    EditorApp app;
    ASSERT_TRUE(app.loadFromString(
        "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"100\" height=\"100\"><style>" +
        std::string(kStyle) + "</style><rect id=\"abc\" width=\"10\" height=\"10\"/></svg>"));
    SelectById(app, "abc");
    ASSERT_TRUE(app.renameSelectedElement(digitId));
    ASSERT_TRUE(app.flushFrame());
    const std::string escaped = "#" + std::string(digitId == "7" ? "\\37 " : "-\\37 ");
    EXPECT_THAT(StyleTextOf(app), ::testing::Optional(escaped + " .x { fill: red } " + escaped +
                                                      "\n.y { fill: blue }"));

    SelectById(app, digitId);
    ASSERT_TRUE(app.renameSelectedElement("abc"));
    ASSERT_TRUE(app.flushFrame());
    EXPECT_THAT(StyleTextOf(app), ::testing::Optional(std::string(kStyle)));
  }
}

TEST(EditorAppRenameTest, RenameKeepsWhitespaceAfterEscapesInTheOldId) {
  const RenameResult result = RenameAndRead(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
         <style>#ab\63  .x { fill: red }</style>
         <rect id="abc" width="10" height="10"/>
         <rect id="r" width="10" height="10" data-x="url(#ab\63  ) red"/>
       </svg>)svg",
      "abc", "z");
  EXPECT_THAT(result.style, ::testing::Optional(std::string("#z .x { fill: red }")));
  EXPECT_THAT(result.dataX, ::testing::Optional(std::string("url(#z ) red")));
}

TEST(EditorAppRenameTest, RenameRewritesHashesInScopePrelude) {
  const RenameResult result = RenameAndRead(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
         <style>@scope (#abc) { .x { fill: red } } @supports (fill: #abc) { .y { fill: blue } }</style>
         <rect id="abc" width="10" height="10"/>
       </svg>)svg",
      "abc", "z");
  EXPECT_THAT(
      result.style,
      ::testing::Optional(std::string(
          "@scope (#z) { .x { fill: red } } @supports (fill: #abc) { .y { fill: blue } }")));
}

TEST(EditorAppRenameTest, RenameRejectsIdsThatCannotBeWrittenAsXml) {
  constexpr std::string_view kRejectDoc =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
         <style>#grad { fill: red }</style>
         <linearGradient id="grad"/>
         <rect id="r" width="10" height="10" fill="url(#grad)"/>
       </svg>)svg";
  for (const std::string_view badId : {"a\001b", "a\377b"}) {
    EditorApp app;
    ASSERT_TRUE(app.loadFromString(std::string(kRejectDoc)));
    const std::string before(app.document().document().source());
    SelectById(app, "grad");
    EXPECT_FALSE(app.renameSelectedElement(badId));
    (void)app.flushFrame();
    EXPECT_THAT(std::string(app.document().document().source()), ::testing::Eq(before));
  }
}

TEST(EditorAppRenameTest, RenameCollisionCheckUsesTheIdNotASelector) {
  constexpr std::string_view kCollisionDoc =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
         <g id="a"><rect id="b" width="10" height="10"/></g>
         <rect id="1a" width="10" height="10"/>
         <rect id="r" width="10" height="10"/>
       </svg>)svg";

  EditorApp app;
  ASSERT_TRUE(app.loadFromString(std::string(kCollisionDoc)));
  SelectById(app, "r");
  EXPECT_FALSE(app.renameSelectedElement("1a")) << "an element already has the id 1a";
  EXPECT_TRUE(app.renameSelectedElement("ab")) << "no element has the id `ab`";
}

TEST(EditorAppRenameTest, RenameRejectsIdsContainingAsciiWhitespace) {
  constexpr std::string_view kDoc =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
         <style>#a { fill: red }</style>
         <rect id="a" width="10" height="10"/>
         <use id="u" href="#a"/>
       </svg>)svg";
  for (const std::string_view badId : {"a b", " a", "a ", "a\tb", "a\nb"}) {
    SCOPED_TRACE(badId);
    EditorApp app;
    ASSERT_TRUE(app.loadFromString(std::string(kDoc)));
    const std::string before(app.document().document().source());
    SelectById(app, "a");
    EXPECT_FALSE(app.renameSelectedElement(badId));
    (void)app.flushFrame();
    EXPECT_THAT(std::string(app.document().document().source()), ::testing::Eq(before));
    EXPECT_FALSE(app.canUndo());
  }
}

TEST(EditorAppRenameTest, RenamePreservesCdataWrapperAndChildCombinatorsInStyle) {
  constexpr std::string_view kBefore =
      "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"100\" height=\"100\">\n"
      "  <style><![CDATA[\n"
      "    #a > .child { fill: red; }\n"
      "  ]]></style>\n"
      "  <g id=\"a\"><rect class=\"child\" width=\"10\" height=\"10\"/></g>\n"
      "</svg>";
  constexpr std::string_view kExpected =
      "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"100\" height=\"100\">\n"
      "  <style><![CDATA[\n"
      "    #b > .child { fill: red; }\n"
      "  ]]></style>\n"
      "  <g id=\"b\"><rect class=\"child\" width=\"10\" height=\"10\"/></g>\n"
      "</svg>";
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(std::string(kBefore)));
  SelectById(app, "a");
  ASSERT_TRUE(app.renameSelectedElement("b"));
  ASSERT_TRUE(app.flushFrame());
  EXPECT_THAT(std::string(app.document().document().source()), ::testing::Eq(kExpected));
  ASSERT_TRUE(app.canUndo());
  app.undo();
  ASSERT_TRUE(app.flushFrame());
  EXPECT_THAT(std::string(app.document().document().source()), ::testing::Eq(kBefore));
  ASSERT_TRUE(app.canRedo());
  app.redo();
  ASSERT_TRUE(app.flushFrame());
  EXPECT_THAT(std::string(app.document().document().source()), ::testing::Eq(kExpected));
}

TEST(EditorAppRenameTest, RenamePreservesUnescapedChildCombinatorInPlainStyle) {
  constexpr std::string_view kBefore =
      "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"100\" height=\"100\">\n"
      "  <style>#a > .child { fill: red; }</style>\n"
      "  <g id=\"a\"><rect class=\"child\" width=\"10\" height=\"10\"/></g>\n"
      "</svg>";
  constexpr std::string_view kExpected =
      "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"100\" height=\"100\">\n"
      "  <style>#b > .child { fill: red; }</style>\n"
      "  <g id=\"b\"><rect class=\"child\" width=\"10\" height=\"10\"/></g>\n"
      "</svg>";
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(std::string(kBefore)));
  SelectById(app, "a");
  ASSERT_TRUE(app.renameSelectedElement("b"));
  ASSERT_TRUE(app.flushFrame());
  EXPECT_THAT(std::string(app.document().document().source()), ::testing::Eq(kExpected));
  ASSERT_TRUE(app.canUndo());
  app.undo();
  ASSERT_TRUE(app.flushFrame());
  EXPECT_THAT(std::string(app.document().document().source()), ::testing::Eq(kBefore));
  ASSERT_TRUE(app.canRedo());
  app.redo();
  ASSERT_TRUE(app.flushFrame());
  EXPECT_THAT(std::string(app.document().document().source()), ::testing::Eq(kExpected));
}

TEST(EditorAppRenameTest, RenameRewritesSmilTimingIdrefListsAndWhitespaceHref) {
  constexpr std::string_view kBefore =
      "<svg xmlns=\"http://www.w3.org/2000/svg\" xmlns:xlink=\"http://www.w3.org/1999/xlink\" "
      "width=\"100\" height=\"100\">\n"
      "  <rect id=\"a\" width=\"10\" height=\"10\"/>\n"
      "  <rect id=\"other\" width=\"10\" height=\"10\" aria-labelledby=\"title a desc\" "
      "aria-describedby=\"a\"/>\n"
      "  <use href=\" #a \" xlink:href=\"  #a\"/>\n"
      "  <animate attributeName=\"x\" begin=\"a.click; other.begin+1s; a.end - 500ms\" "
      "end=\"a.end; a.repeat(2)+0.5s\" dur=\"2s\"/>\n"
      "</svg>";
  constexpr std::string_view kExpected =
      "<svg xmlns=\"http://www.w3.org/2000/svg\" xmlns:xlink=\"http://www.w3.org/1999/xlink\" "
      "width=\"100\" height=\"100\">\n"
      "  <rect id=\"renamed\" width=\"10\" height=\"10\"/>\n"
      "  <rect id=\"other\" width=\"10\" height=\"10\" aria-labelledby=\"title renamed desc\" "
      "aria-describedby=\"renamed\"/>\n"
      "  <use href=\" #renamed \" xlink:href=\"  #renamed\"/>\n"
      "  <animate attributeName=\"x\" begin=\"renamed.click; other.begin+1s; renamed.end - 500ms\" "
      "end=\"renamed.end; renamed.repeat(2)+0.5s\" dur=\"2s\"/>\n"
      "</svg>";
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(std::string(kBefore)));
  SelectById(app, "a");
  ASSERT_TRUE(app.renameSelectedElement("renamed"));
  ASSERT_TRUE(app.flushFrame());
  EXPECT_THAT(std::string(app.document().document().source()), ::testing::Eq(kExpected));
  ASSERT_TRUE(app.canUndo());
  app.undo();
  ASSERT_TRUE(app.flushFrame());
  EXPECT_THAT(std::string(app.document().document().source()), ::testing::Eq(kBefore));
  ASSERT_TRUE(app.canRedo());
  app.redo();
  ASSERT_TRUE(app.flushFrame());
  EXPECT_THAT(std::string(app.document().document().source()), ::testing::Eq(kExpected));
}

TEST(EditorAppRenameTest, RenameRepointsAnimatedHrefValues) {
  constexpr std::string_view kBefore = R"svg(<svg xmlns="http://www.w3.org/2000/svg">
  <g id="b"/>
  <use href="#c">
    <animate attributeName="href" values="#c; #b ;#%62;other.svg#b"/>
    <animate attributeName="xlink:href" from="#b" to=" #b " by="#b"/>
    <set attributeName="href" to="#b"/>
    <animate attributeName="fill" values="#b;#c" from="#b" to="#b" by="#b"/>
    <set attributeName="fill" to="#b"/>
    <animate xmlns="urn:test" attributeName="href" values="#b"/>
  </use>
</svg>)svg";
  constexpr std::string_view kExpected = R"svg(<svg xmlns="http://www.w3.org/2000/svg">
  <g id="d;e"/>
  <use href="#c">
    <animate attributeName="href" values="#c; #d%3Be ;#d%3Be;other.svg#b"/>
    <animate attributeName="xlink:href" from="#d;e" to=" #d;e " by="#d;e"/>
    <set attributeName="href" to="#d;e"/>
    <animate attributeName="fill" values="#b;#c" from="#b" to="#b" by="#b"/>
    <set attributeName="fill" to="#b"/>
    <animate xmlns="urn:test" attributeName="href" values="#b"/>
  </use>
</svg>)svg";
  EditorApp app;
  ASSERT_THAT(app.loadFromString(std::string(kBefore)), ::testing::IsTrue());
  SelectById(app, "b");
  ASSERT_THAT(app.renameSelectedElement("d;e"), ::testing::IsTrue());
  ASSERT_THAT(app.flushFrame(), ::testing::IsTrue());
  EXPECT_THAT(std::string(app.document().document().source()), ::testing::Eq(kExpected));

  // Every reference still names the element, so another rename finds all of them.
  ASSERT_THAT(app.renameSelectedElement("b"), ::testing::IsTrue());
  ASSERT_THAT(app.flushFrame(), ::testing::IsTrue());
  EXPECT_THAT(std::string(app.document().document().source()),
              ::testing::HasSubstr("values=\"#c; #b ;#b;other.svg#b\""));

  for (const std::string_view source : {kExpected, kBefore}) {
    ASSERT_THAT(app.canUndo(), ::testing::IsTrue());
    app.undo();
    ASSERT_THAT(app.flushFrame(), ::testing::IsTrue());
    EXPECT_THAT(std::string(app.document().document().source()), ::testing::Eq(source));
  }
}

TEST(EditorAppRenameTest, RenameRewritesCssNestingScopeDeclsSupportsSelectorAttrAndCdo) {
  constexpr std::string_view kBefore =
      "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"100\" height=\"100\">\n"
      "  <style><![CDATA[\n"
      "    <!-- @media all { #a { fill: red; } }\n"
      "    @supports selector(#a) and (fill: #a) { .ok { opacity: 1; } }\n"
      "    @scope (#a) { fill: url(#a); .inner { stroke: blue; } }\n"
      "    .card { & #a { fill: green; } #a & { fill: #a; } }\n"
      "    [href=\"#a\"], [id=\"a\"], [xlink|href=' #a '] { opacity: 0.5; }\n"
      "  ]]></style>\n"
      "  <linearGradient id=\"a\"/>\n"
      "</svg>";
  constexpr std::string_view kExpected =
      "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"100\" height=\"100\">\n"
      "  <style><![CDATA[\n"
      "    <!-- @media all { #z { fill: red; } }\n"
      "    @supports selector(#z) and (fill: #a) { .ok { opacity: 1; } }\n"
      "    @scope (#z) { fill: url(#z); .inner { stroke: blue; } }\n"
      "    .card { & #z { fill: green; } #z & { fill: #a; } }\n"
      "    [href=\"#z\"], [id=\"z\"], [xlink|href=' #z '] { opacity: 0.5; }\n"
      "  ]]></style>\n"
      "  <linearGradient id=\"z\"/>\n"
      "</svg>";
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(std::string(kBefore)));
  SelectById(app, "a");
  ASSERT_TRUE(app.renameSelectedElement("z"));
  ASSERT_TRUE(app.flushFrame());
  EXPECT_THAT(std::string(app.document().document().source()), ::testing::Eq(kExpected));
  ASSERT_TRUE(app.canUndo());
  app.undo();
  ASSERT_TRUE(app.flushFrame());
  EXPECT_THAT(std::string(app.document().document().source()), ::testing::Eq(kBefore));
  ASSERT_TRUE(app.canRedo());
  app.redo();
  ASSERT_TRUE(app.flushFrame());
  EXPECT_THAT(std::string(app.document().document().source()), ::testing::Eq(kExpected));
}

TEST(EditorAppRenameTest, RenamePreservesPaddedCDataMultiCDataCommentSplitAndCrLfStyle) {
  constexpr std::string_view kBefore =
      "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"100\" height=\"100\">\r\n"
      "  <style>\r\n"
      "    <![CDATA[#a > .c { fill: url(#a); }]]>\r\n"
      "      </style>\r\n"
      "  <style>#a {} <![CDATA[.x { fill: red; }]]></style>\r\n"
      "  <style><![CDATA[#a { opacity: 1; }]]><![CDATA[#a > .b { fill: red; }]]></style>\r\n"
      "  <style>/*1*/#other{}<!-- keep -->#a &gt; .c { fill: red; }\r\n"
      "    #a { opacity: 0.5; }</style>\r\n"
      "  <rect id=\"a\" class=\"x\" width=\"10\" height=\"10\"/>\r\n"
      "</svg>";
  constexpr std::string_view kExpected =
      "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"100\" height=\"100\">\r\n"
      "  <style>\r\n"
      "    <![CDATA[#renamed > .c { fill: url(#renamed); }]]>\r\n"
      "      </style>\r\n"
      "  <style>#renamed {} <![CDATA[.x { fill: red; }]]></style>\r\n"
      "  <style><![CDATA[#renamed { opacity: 1; }]]><![CDATA[#renamed > .b { fill: red; "
      "}]]></style>\r\n"
      "  <style>/*1*/#other{}<!-- keep -->#renamed &gt; .c { fill: red; }\r\n"
      "    #renamed { opacity: 0.5; }</style>\r\n"
      "  <rect id=\"renamed\" class=\"x\" width=\"10\" height=\"10\"/>\r\n"
      "</svg>";
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(std::string(kBefore)));
  SelectById(app, "a");
  ASSERT_TRUE(app.renameSelectedElement("renamed"));
  ASSERT_TRUE(app.flushFrame());
  EXPECT_THAT(std::string(app.document().document().source()), ::testing::Eq(kExpected));
  const auto firstStyle = app.document().document().querySelector("style");
  ASSERT_TRUE(firstStyle.has_value());
  EXPECT_THAT(std::string(firstStyle->cast<svg::SVGStyleElement>().textContent().str()),
              ::testing::HasSubstr("#renamed > .c { fill: url(#renamed); }"));
  const auto secondStyle = app.document().document().querySelector("style:nth-of-type(2)");
  ASSERT_TRUE(secondStyle.has_value());
  EXPECT_THAT(std::string(secondStyle->cast<svg::SVGStyleElement>().textContent().str()),
              ::testing::AllOf(::testing::HasSubstr("#renamed {}"),
                               ::testing::HasSubstr(".x { fill: red; }")));
  ASSERT_TRUE(app.canUndo());
  app.undo();
  ASSERT_TRUE(app.flushFrame());
  EXPECT_THAT(std::string(app.document().document().source()), ::testing::Eq(kBefore));
  ASSERT_TRUE(app.canRedo());
  app.redo();
  ASSERT_TRUE(app.flushFrame());
  EXPECT_THAT(std::string(app.document().document().source()), ::testing::Eq(kExpected));
}

TEST(EditorAppRenameTest, RenameHandlesHyphenatedSmilIdsScientificOffsetsAndDigitClockValues) {
  constexpr std::string_view kHyphenSvg =
      "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"100\" height=\"100\">\n"
      "  <rect id=\"rect-1\" width=\"10\" height=\"10\"/>\n"
      "  <animate id=\"anim\" begin=\"rect-1.click; rect-1.end+1e-2s; 1.5s\" "
      "end=\"rect-1.repeat(2)-250ms\"/>\n"
      "</svg>";
  EditorApp hyphenApp;
  ASSERT_TRUE(hyphenApp.loadFromString(std::string(kHyphenSvg)));
  SelectById(hyphenApp, "rect-1");
  ASSERT_TRUE(hyphenApp.renameSelectedElement("box-9"));
  ASSERT_TRUE(hyphenApp.flushFrame());
  const auto anim = hyphenApp.document().document().querySelector("#anim");
  ASSERT_TRUE(anim.has_value());
  EXPECT_THAT(anim->getAttribute("begin"),
              ::testing::Optional(::testing::Eq("box-9.click; box-9.end+1e-2s; 1.5s")));
  EXPECT_THAT(anim->getAttribute("end"),
              ::testing::Optional(::testing::Eq("box-9.repeat(2)-250ms")));

  constexpr std::string_view kDigitSvg =
      "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"100\" height=\"100\">\n"
      "  <rect id=\"1\" width=\"10\" height=\"10\"/>\n"
      "  <animate id=\"anim\" begin=\"1.5s; 1.click\" end=\"-1.5s; 1.end+0.5s\"/>\n"
      "</svg>";
  EditorApp digitApp;
  ASSERT_TRUE(digitApp.loadFromString(std::string(kDigitSvg)));
  SelectById(digitApp, "1");
  ASSERT_TRUE(digitApp.renameSelectedElement("one"));
  ASSERT_TRUE(digitApp.flushFrame());
  const auto digitAnim = digitApp.document().document().querySelector("#anim");
  ASSERT_TRUE(digitAnim.has_value());
  EXPECT_THAT(digitAnim->getAttribute("begin"),
              ::testing::Optional(::testing::Eq("1.5s; one.click")));
  EXPECT_THAT(digitAnim->getAttribute("end"),
              ::testing::Optional(::testing::Eq("-1.5s; one.end+0.5s")));
}

TEST(EditorAppRenameTest, RenamePreservesNamespacedCssIdAttributeSelectors) {
  constexpr std::string_view kBefore =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" xmlns:foo="urn:example:foo" width="100" height="100">
        <style>
          @namespace foo "urn:example:foo";
          @namespace xlink "http://www.w3.org/1999/xlink";
          [foo|id="a"] { fill: green; }
          [foo|href="#a"] { stroke-dasharray: 4; }
          [id="a"] { fill: red; }
          [|id="a"] { stroke: blue; }
          [*|id="a"] { opacity: 0.5; }
          [xlink|href="#a"] { stroke-width: 2; }
        </style>
        <rect id="a" foo:id="a" width="10" height="10"/>
      </svg>)svg";
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(std::string(kBefore)));
  SelectById(app, "a");
  ASSERT_TRUE(app.renameSelectedElement("b"));
  ASSERT_TRUE(app.flushFrame());

  const auto style = app.document().document().querySelector("style");
  ASSERT_TRUE(style.has_value());
  const std::string css(style->cast<svg::SVGStyleElement>().textContent().str());
  EXPECT_THAT(css, ::testing::HasSubstr(R"([foo|id="a"])"));
  EXPECT_THAT(css, ::testing::HasSubstr(R"([foo|href="#a"])"));
  EXPECT_THAT(css, ::testing::HasSubstr(R"([id="b"])"));
  EXPECT_THAT(css, ::testing::HasSubstr(R"([|id="b"])"));
  EXPECT_THAT(css, ::testing::HasSubstr(R"([*|id="b"])"));
  EXPECT_THAT(css, ::testing::HasSubstr(R"([xlink|href="#b"])"));
  EXPECT_THAT(std::string(app.document().document().source()),
              ::testing::HasSubstr(R"(foo:id="a")"));
}

TEST(EditorAppRenameTest,
     RenameRejectsStylesheetExceedingReplacementBudgetWithoutMutatingDocument) {
  std::string svg =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100"><style>)svg";
  svg.reserve(80000u);
  for (int i = 0; i < 17000; ++i) {
    if (i > 0) {
      svg.push_back(',');
    }
    svg.append("#a");
  }
  svg.append(R"svg({fill:red}</style><rect id="a" width="10" height="10"/></svg>)svg");

  EditorApp app;
  ASSERT_TRUE(app.loadFromString(svg));
  const std::string sourceBefore(app.document().document().source());
  SelectById(app, "a");

  EXPECT_FALSE(app.renameSelectedElement("renamed"));
  EXPECT_FALSE(app.flushFrame());
  EXPECT_FALSE(app.canUndo());
  EXPECT_THAT(std::string(app.document().document().source()), ::testing::Eq(sourceBefore));
  EXPECT_TRUE(app.document().document().querySelector("#a").has_value());
}

TEST(EditorAppRenameTest,
     RenameRejectsIdRefListAndSmilTimingExceedingBudgetWithoutMutatingDocument) {
  const std::string longNewId(1024u, 'b');

  // 1. Oversized ARIA IDREF list: 20,000 references to `a` with a 1,024-byte replacement id.
  {
    std::string svg = R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
      <rect id="a" width="10" height="10"/>
      <rect id="consumer" aria-labelledby=")svg";
    svg.reserve(50000u);
    for (int i = 0; i < 20000; ++i) {
      if (i > 0) {
        svg.push_back(' ');
      }
      svg.push_back('a');
    }
    svg.append(R"svg(" width="10" height="10"/></svg>)svg");

    EditorApp app;
    ASSERT_TRUE(app.loadFromString(svg));
    const std::string sourceBefore(app.document().document().source());
    SelectById(app, "a");

    EXPECT_THAT(app.renameSelectedElement(longNewId), ::testing::IsFalse());
    EXPECT_THAT(app.flushFrame(), ::testing::IsFalse());
    EXPECT_THAT(app.canUndo(), ::testing::IsFalse());
    EXPECT_THAT(std::string(app.document().document().source()), ::testing::Eq(sourceBefore));
    EXPECT_THAT(app.document().document().querySelector("#a"), ::testing::Optional(::testing::_));
  }

  // 2. Oversized SMIL timing list: 20,000 `a.begin` entries with a 1,024-byte replacement id.
  {
    std::string svg = R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
      <rect id="a" width="10" height="10"/>
      <animate id="anim" begin=")svg";
    svg.reserve(180000u);
    for (int i = 0; i < 20000; ++i) {
      if (i > 0) {
        svg.push_back(';');
      }
      svg.append("a.begin");
    }
    svg.append(R"svg("/></svg>)svg");

    EditorApp app;
    ASSERT_TRUE(app.loadFromString(svg));
    const std::string sourceBefore(app.document().document().source());
    SelectById(app, "a");

    EXPECT_THAT(app.renameSelectedElement(longNewId), ::testing::IsFalse());
    EXPECT_THAT(app.flushFrame(), ::testing::IsFalse());
    EXPECT_THAT(app.canUndo(), ::testing::IsFalse());
    EXPECT_THAT(std::string(app.document().document().source()), ::testing::Eq(sourceBefore));
    EXPECT_THAT(app.document().document().querySelector("#a"), ::testing::Optional(::testing::_));
  }
}

TEST(EditorAppRenameTest, RenameUndoRestoresUrlAndStyleTextBytes) {
  constexpr std::string_view kUndoDoc =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
         <style>#grad { fill: red } .a { fill: URL(  '#grad'  ) }</style>
         <linearGradient id="grad"/>
         <rect id="r" width="10" height="10" fill="url(  #grad )"/>
       </svg>)svg";

  EditorApp app;
  ASSERT_TRUE(app.loadFromString(std::string(kUndoDoc)));
  SelectById(app, "grad");
  EXPECT_TRUE(app.renameSelectedElement("g.2"));
  ASSERT_TRUE(app.flushFrame());
  const std::string renamed(app.document().document().source());
  EXPECT_THAT(renamed, ::testing::HasSubstr(R"(#g\.2 { fill: red } .a { fill: URL(  '#g.2'  ) })"));
  EXPECT_THAT(renamed, ::testing::HasSubstr(R"svg(fill="url(  #g.2 )")svg"));

  app.undo();
  ASSERT_TRUE(app.flushFrame());
  EXPECT_THAT(std::string(app.document().document().source()), ::testing::Eq(kUndoDoc));
  app.redo();
  ASSERT_TRUE(app.flushFrame());
  EXPECT_THAT(std::string(app.document().document().source()), ::testing::Eq(renamed));
}

TEST(EditorAppRenameTest, RenameRepointsIdSelectorFollowedByPseudoClass) {
  constexpr std::string_view kPseudoDoc =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
         <style>#grad:hover { fill: red } #grad.x { fill: blue }</style>
         <rect id="grad" width="10" height="10"/>
       </svg>)svg";

  EditorApp app;
  ASSERT_TRUE(app.loadFromString(std::string(kPseudoDoc)));
  SelectById(app, "grad");
  EXPECT_TRUE(app.renameSelectedElement("g2"));
  ASSERT_TRUE(app.flushFrame());

  EXPECT_THAT(StyleTextOf(app),
              ::testing::Optional(std::string("#g2:hover { fill: red } #g2.x { fill: blue }")));
}

TEST(EditorAppRenameTest, RenameRepointsOnlyExactUrlIdTokensWithIdCharSuffixes) {
  constexpr std::string_view kBoundaryDoc =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
         <defs><linearGradient id="grad"/></defs>
         <rect id="r" x="0" y="0" width="50" height="50"
               data-refs="url(#grad) url(#grad-a) url(#grad_a) url(#grad:variant) url(#grad.variant) url(#grad9) url(#gradA)"/>
       </svg>)svg";

  EditorApp app;
  ASSERT_TRUE(app.loadFromString(std::string(kBoundaryDoc)));
  SelectById(app, "grad");
  EXPECT_TRUE(app.renameSelectedElement("g2"));
  ASSERT_TRUE(app.flushFrame());

  EXPECT_EQ(AttrOf(app, "r", "data-refs"),
            "url(#g2) url(#grad-a) url(#grad_a) url(#grad:variant) "
            "url(#grad.variant) url(#grad9) url(#gradA)");
}

TEST(EditorAppRenameTest, RefusesEmptySameAndDuplicateIds) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(std::string(kGradientDoc)));
  SelectById(app, "r");
  EXPECT_FALSE(app.renameSelectedElement("")) << "empty id";
  EXPECT_FALSE(app.renameSelectedElement("r")) << "same id";
  EXPECT_FALSE(app.renameSelectedElement("grad")) << "id already used by another element";
  // None of the refusals mutated the document.
  EXPECT_EQ(AttrOf(app, "r", "fill"), "url(#grad)");
}

TEST(EditorAppRenameTest, RefusesWithoutSingleSelectionOrWhenLocked) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(std::string(kGradientDoc)));
  app.setSelection(std::nullopt);
  EXPECT_FALSE(app.renameSelectedElement("x"));

  {
    const std::optional<svg::SVGElement> r = app.document().document().querySelector("#r");
    ASSERT_TRUE(r.has_value());
    app.setElementLocked(*r, true);
  }
  ASSERT_TRUE(app.flushFrame());
  SelectById(app, "r");
  EXPECT_FALSE(app.renameSelectedElement("rect2")) << "a locked element must not rename";
  EXPECT_TRUE(app.document().document().querySelector("#r").has_value());
}

TEST(EditorAppGroupEditTest, ConstrainsSelectionMarqueeAndSelectAllToScope) {
  constexpr std::string_view kScopedSvg =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="200" height="120">
        <g id="scope">
          <rect id="inside" x="10" y="10" width="30" height="30"/>
          <g id="nested"><circle id="nestedChild" cx="80" cy="25" r="15"/></g>
        </g>
        <rect id="outside" x="140" y="10" width="30" height="30"/>
      </svg>)svg";
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kScopedSvg));
  const svg::SVGElement scope = *app.document().document().querySelector("#scope");
  const svg::SVGElement inside = *app.document().document().querySelector("#inside");
  const svg::SVGElement outside = *app.document().document().querySelector("#outside");

  ASSERT_TRUE(app.enterGroupEdit(scope));
  EXPECT_EQ(app.editingScope(), std::optional<svg::SVGElement>(scope));
  EXPECT_FALSE(app.hasSelection());

  app.setSelection(outside);
  EXPECT_FALSE(app.hasSelection());
  app.setSelection(std::vector<svg::SVGElement>{inside, outside, scope});
  EXPECT_THAT(ElementIds(app.selectedElements()), ::testing::ElementsAre("inside"));

  EXPECT_THAT(ElementIds(app.selectableElements()),
              ::testing::ElementsAre("inside", "nestedChild"));
  EXPECT_THAT(ElementIds(app.hitTestRect(Box2d::FromXYWH(0, 0, 200, 120))),
              ::testing::ElementsAre("inside", "nestedChild"));
  EXPECT_THAT(app.hitTest(Vector2d(20, 20)),
              ::testing::Optional(::testing::Property(&svg::SVGElement::id, RcString("inside"))));
  EXPECT_FALSE(app.hitTest(Vector2d(150, 20)).has_value());
}

TEST(EditorAppGroupEditTest, ScopedHitTestingPassesThroughOutOfScopeOccluders) {
  constexpr std::string_view kOccludedSvg =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
        <g id="scope"><rect id="inside" x="10" y="10" width="60" height="60" fill="red"/></g>
        <rect id="outside" x="10" y="10" width="60" height="60" fill="blue"/>
      </svg>)svg";
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kOccludedSvg));
  EXPECT_EQ(app.hitTest(Vector2d(20, 20))->id(), "outside");
  ASSERT_TRUE(app.enterGroupEdit(*app.document().document().querySelector("#scope")));

  const std::optional<svg::SVGGraphicsElement> hit = app.hitTest(Vector2d(20, 20));
  ASSERT_TRUE(hit.has_value());
  EXPECT_EQ(hit->id(), "inside");
}

TEST(EditorAppGroupEditTest, SupportsNestedEntryAndOneLevelExit) {
  constexpr std::string_view kNestedSvg =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg"><g id="outer"><g id="inner"><rect id="leaf" width="10" height="10"/></g></g></svg>)svg";
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kNestedSvg));
  const svg::SVGElement outer = *app.document().document().querySelector("#outer");
  const svg::SVGElement inner = *app.document().document().querySelector("#inner");

  ASSERT_TRUE(app.enterGroupEdit(outer));
  ASSERT_TRUE(app.enterGroupEdit(inner));
  EXPECT_EQ(app.editingScope(), std::optional<svg::SVGElement>(inner));

  ASSERT_TRUE(app.exitGroupEdit());
  EXPECT_EQ(app.editingScope(), std::optional<svg::SVGElement>(outer));
  EXPECT_EQ(app.selectedElement(), std::optional<svg::SVGElement>(inner));

  ASSERT_TRUE(app.exitGroupEdit());
  EXPECT_FALSE(app.editingScope().has_value());
  EXPECT_EQ(app.selectedElement(), std::optional<svg::SVGElement>(outer));
  EXPECT_FALSE(app.exitGroupEdit());
}

TEST(EditorAppGroupEditTest, RejectsNonGroupDetachedLockedAndOutsideNestedScopes) {
  constexpr std::string_view kScopedSvg =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg"><g id="a"><g id="nested"/></g><g id="b"/><rect id="leaf"/></svg>)svg";
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kScopedSvg));
  const svg::SVGElement a = *app.document().document().querySelector("#a");
  const svg::SVGElement b = *app.document().document().querySelector("#b");
  const svg::SVGElement leaf = *app.document().document().querySelector("#leaf");

  EXPECT_FALSE(app.enterGroupEdit(leaf));
  ASSERT_TRUE(app.enterGroupEdit(a));
  EXPECT_FALSE(app.enterGroupEdit(b));
  EXPECT_FALSE(app.enterGroupEdit(a));
  ASSERT_TRUE(app.exitGroupEdit());

  app.setElementLocked(b, true);
  ASSERT_TRUE(app.flushFrame());
  EXPECT_FALSE(app.enterGroupEdit(b));
}

TEST(EditorAppGroupEditTest, AbsoluteArrangeStopsAtActiveScope) {
  constexpr std::string_view kArrangeSvg =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg"><g id="scope"><g id="wrapper"><rect id="moving"/></g><rect id="fixed"/></g><rect id="outside"/></svg>)svg";
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kArrangeSvg));
  const svg::SVGElement scope = *app.document().document().querySelector("#scope");
  const svg::SVGElement moving = *app.document().document().querySelector("#moving");
  ASSERT_TRUE(app.enterGroupEdit(scope));
  app.setSelection(moving);

  ASSERT_TRUE(app.reorderSelectedElement(EditorApp::ZOrder::BringToFront));
  ASSERT_TRUE(app.flushFrame());

  const svg::SVGElement moved = *app.document().document().querySelector("#moving");
  EXPECT_EQ(moved.parentElement(), std::optional<svg::SVGElement>(scope));
  EXPECT_EQ(scope.lastChild(), std::optional<svg::SVGElement>(moved));
  EXPECT_EQ(app.editingScope(), std::optional<svg::SVGElement>(scope));
}

TEST(EditorAppGroupTest, GroupAvailabilityReportsEachRejectionReason) {
  EditorApp app;

  // No document loaded.
  EXPECT_EQ(app.groupSelectionAvailability().reason, "No SVG document is loaded");

  ASSERT_TRUE(app.loadFromString(std::string(kThreeRects)));

  // Fewer than two elements selected.
  SelectById(app, "r1");
  EXPECT_EQ(app.groupSelectionAvailability().reason, "Select at least two adjacent elements");

  // Two selected but not adjacent siblings (r1 and r3 straddle r2).
  const auto r1 = app.document().document().querySelector("#r1");
  const auto r3 = app.document().document().querySelector("#r3");
  ASSERT_TRUE(r1.has_value());
  ASSERT_TRUE(r3.has_value());
  app.setSelection(std::vector<svg::SVGElement>{*r1, *r3});
  EXPECT_EQ(app.groupSelectionAvailability().reason, "Selected elements must be adjacent");

  // Two selected under different parents (detached from a common container).
  ASSERT_TRUE(app.loadFromString(R"svg(<svg xmlns="http://www.w3.org/2000/svg">
    <g id="g1"><rect id="a" width="10" height="10"/></g>
    <g id="g2"><rect id="b" width="10" height="10"/></g>
  </svg>)svg"));
  const auto a = app.document().document().querySelector("#a");
  const auto b = app.document().document().querySelector("#b");
  ASSERT_TRUE(a.has_value());
  ASSERT_TRUE(b.has_value());
  app.setSelection(std::vector<svg::SVGElement>{*a, *b});
  EXPECT_EQ(app.groupSelectionAvailability().reason,
            "Select unlocked elements with the same parent");
}

TEST(EditorAppGroupTest, GroupAvailabilityRejectsLockedCommonParent) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(R"svg(<svg xmlns="http://www.w3.org/2000/svg">
    <g id="box"><rect id="a" width="10" height="10"/><rect id="b" x="20" width="10" height="10"/></g>
  </svg>)svg"));
  const auto box = app.document().document().querySelector("#box");
  ASSERT_TRUE(box.has_value());
  app.setElementLocked(*box, true);
  ASSERT_TRUE(app.flushFrame());

  const auto a = app.document().document().querySelector("#a");
  const auto b = app.document().document().querySelector("#b");
  ASSERT_TRUE(a.has_value());
  ASSERT_TRUE(b.has_value());
  app.setSelection(std::vector<svg::SVGElement>{*a, *b});
  EXPECT_EQ(app.groupSelectionAvailability().reason,
            "Selected elements need an editable container");
  EXPECT_FALSE(app.groupSelection());
}

TEST(EditorAppGroupTest, UngroupAvailabilityReportsEachRejectionReason) {
  EditorApp app;

  EXPECT_EQ(app.ungroupSelectionAvailability().reason, "No SVG document is loaded");

  // A non-group single selection.
  ASSERT_TRUE(app.loadFromString(std::string(kThreeRects)));
  SelectById(app, "r1");
  EXPECT_EQ(app.ungroupSelectionAvailability().reason, "Select one group");

  // A group carrying attributes cannot be ungrouped without losing them.
  ASSERT_TRUE(app.loadFromString(R"svg(<svg xmlns="http://www.w3.org/2000/svg">
    <g id="attrs" transform="translate(2 3)"><rect id="a" width="10" height="10"/></g>
  </svg>)svg"));
  auto attrs = app.document().document().querySelector("#attrs");
  ASSERT_TRUE(attrs.has_value());
  app.setSelection(*attrs);
  EXPECT_EQ(app.ungroupSelectionAvailability().reason, "Remove group attributes before ungrouping");

  // An empty attribute-free group has nothing to ungroup. It carries no id, so
  // it is selected via the document tree rather than a query.
  ASSERT_TRUE(app.loadFromString(R"svg(<svg xmlns="http://www.w3.org/2000/svg"><g></g></svg>)svg"));
  const auto emptyGroup = app.document().document().svgElement().firstChild();
  ASSERT_TRUE(emptyGroup.has_value());
  ASSERT_EQ(emptyGroup->tryType(), svg::ElementType::G);
  app.setSelection(*emptyGroup);
  EXPECT_EQ(app.ungroupSelectionAvailability().reason, "The selected group is empty");
}

TEST(EditorAppGroupTest, UngroupAvailabilityRejectsLockedGroup) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg"><g id="g"><rect id="a" width="10" height="10"/></g></svg>)svg"));
  const auto group = app.document().document().querySelector("#g");
  ASSERT_TRUE(group.has_value());
  app.setElementLocked(*group, true);
  ASSERT_TRUE(app.flushFrame());
  app.setSelection(*group);
  EXPECT_EQ(app.ungroupSelectionAvailability().reason, "Select an unlocked attached group");
  EXPECT_FALSE(app.ungroupSelection());
}

TEST(EditorAppTest, RevertToCleanSourceFailsWithoutCleanSource) {
  EditorApp app;
  // A fresh app has never captured a clean source snapshot.
  EXPECT_FALSE(app.revertToCleanSource());

  ASSERT_TRUE(app.loadFromString(std::string(kThreeRects)));
  // loadFromString does not set the clean-source snapshot, so revert is still a
  // no-op until setCleanSourceText records one.
  EXPECT_FALSE(app.revertToCleanSource());
}

TEST(EditorAppTest, MoveElementBeforeRejectsInvalidTargets) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(R"svg(<svg xmlns="http://www.w3.org/2000/svg">
    <g id="group"><rect id="child" width="10" height="10"/></g>
    <rect id="sibling" x="20" width="10" height="10"/>
  </svg>)svg"));
  const svg::SVGElement root = app.document().document().svgElement();
  const auto group = app.document().document().querySelector("#group");
  const auto child = app.document().document().querySelector("#child");
  const auto sibling = app.document().document().querySelector("#sibling");
  ASSERT_TRUE(group.has_value());
  ASSERT_TRUE(child.has_value());
  ASSERT_TRUE(sibling.has_value());

  // The document root cannot be moved.
  EXPECT_FALSE(app.moveElementBefore(root, root, std::nullopt, "Move"));
  // A container cannot be moved into its own descendant.
  EXPECT_FALSE(app.moveElementBefore(*group, *child, std::nullopt, "Move"));
  // The reference sibling must be a child of the destination parent.
  EXPECT_FALSE(app.moveElementBefore(*child, root, *child, "Move"));
  EXPECT_FALSE(app.moveElementBefore(*sibling, root, *child, "Move"));
  // Moving an element to the position it already occupies is a no-op rejection.
  EXPECT_FALSE(app.moveElementBefore(*child, *group, std::nullopt, "Move"));
  EXPECT_FALSE(app.flushFrame()) << "no rejected move should queue a mutation";
}

TEST(EditorAppTest, MoveElementBeforeRejectsLockedElementOrParent) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(R"svg(<svg xmlns="http://www.w3.org/2000/svg">
    <rect id="a" width="10" height="10"/>
    <g id="dest"><rect id="anchor" width="10" height="10"/></g>
  </svg>)svg"));
  const auto a = app.document().document().querySelector("#a");
  const auto dest = app.document().document().querySelector("#dest");
  const auto anchor = app.document().document().querySelector("#anchor");
  ASSERT_TRUE(a.has_value());
  ASSERT_TRUE(dest.has_value());
  ASSERT_TRUE(anchor.has_value());

  app.setElementLocked(*a, true);
  ASSERT_TRUE(app.flushFrame());
  EXPECT_FALSE(app.moveElementBefore(*a, *dest, *anchor, "Move"))
      << "a locked element must not move";

  app.setElementLocked(*a, false);
  app.setElementLocked(*dest, true);
  ASSERT_TRUE(app.flushFrame());
  EXPECT_FALSE(app.moveElementBefore(*a, *dest, *anchor, "Move"))
      << "moving into a locked parent must be rejected";
  EXPECT_FALSE(app.flushFrame());
}

TEST(EditorAppTest, SelectableElementsAndHitTestRectIncludeImages) {
  constexpr std::string_view kSvg = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="200" height="200">
      <defs>
        <pattern id="pat" width="10" height="10">
          <image id="def-img" x="0" y="0" width="10" height="10"
                 href="data:image/gif;base64,R0lGODlhAQABAIABAP8AAP///yH5BAEAAAEALAAAAAABAAEAAAICTAEAOw=="/>
        </pattern>
      </defs>
      <image id="bg-img" x="0" y="0" width="200" height="200"
             href="data:image/gif;base64,R0lGODlhAQABAIABAP8AAP///yH5BAEAAAEALAAAAAABAAEAAAICTAEAOw=="/>
      <image id="target-img" x="70" y="70" width="20" height="20"
             href="data:image/gif;base64,R0lGODlhAQABAIABAP8AAP///yH5BAEAAAEALAAAAAABAAEAAAICTAEAOw=="/>
    </svg>
  )svg";

  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kSvg));

  EXPECT_THAT(ElementIds(app.selectableElements()), ::testing::ElementsAre("bg-img", "target-img"));

  // A small interior marquee selects #target-img without grabbing the enclosing #bg-img.
  EXPECT_THAT(ElementIds(app.hitTestRect(Box2d::FromXYWH(65.0, 65.0, 30.0, 30.0))),
              ::testing::ElementsAre("target-img"));
}

TEST(EditorAppTest, AddLayerGoesOnTopWhenNothingIsSelected) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kTrivialSvg));
  const std::string sourceBefore(app.document().document().source());

  ASSERT_TRUE(app.addLayer().has_value());
  ASSERT_TRUE(app.flushFrame());

  EXPECT_THAT(RootChildIds(app), ::testing::ElementsAre("r1", "r2", "layer-1"));
  EXPECT_THAT(ElementIds(app.selectedElements()), ::testing::ElementsAre("layer-1"));
  EXPECT_THAT(std::string(app.document().document().source()),
              ::testing::HasSubstr(R"(<g id="layer-1")"));
  EXPECT_EQ(app.undoTimeline().entryCount(), 1u);
  EXPECT_THAT(app.undoTimeline().nextUndoLabel(), ::testing::Optional(std::string("New layer")));

  app.undo();
  ASSERT_TRUE(app.flushFrame());
  EXPECT_EQ(app.document().document().source(), sourceBefore);
  EXPECT_THAT(ElementIds(app.selectedElements()), ::testing::IsEmpty());

  app.redo();
  ASSERT_TRUE(app.flushFrame());
  EXPECT_THAT(RootChildIds(app), ::testing::ElementsAre("r1", "r2", "layer-1"));
}

TEST(EditorAppTest, AddLayerGoesDirectlyAboveTheLayerHoldingTheSelection) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(R"svg(<svg xmlns="http://www.w3.org/2000/svg">
      <g id="back"><rect id="inner" width="10" height="10"/></g>
      <g id="front"><rect width="10" height="10"/></g>
    </svg>)svg"));
  const std::optional<svg::SVGElement> inner = app.document().document().querySelector("#inner");
  ASSERT_TRUE(inner.has_value());
  app.setSelection(*inner);

  ASSERT_TRUE(app.addLayer().has_value());
  ASSERT_TRUE(app.flushFrame());

  EXPECT_THAT(RootChildIds(app), ::testing::ElementsAre("back", "layer-3", "front"))
      << "two existing layers make the new one layer-3, placed just above the selection's layer";
  EXPECT_THAT(ElementIds(app.selectedElements()), ::testing::ElementsAre("layer-3"));
}

TEST(EditorAppTest, AddLayerSkipsIdsAlreadyInUse) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(R"svg(<svg xmlns="http://www.w3.org/2000/svg">
      <g id="art"><rect id="layer-2" width="10" height="10"/></g>
    </svg>)svg"));

  ASSERT_TRUE(app.addLayer().has_value());
  ASSERT_TRUE(app.flushFrame());

  EXPECT_THAT(RootChildIds(app), ::testing::ElementsAre("art", "layer-3"));
}

TEST(EditorAppTest, AddLayerIsRefusedWhenTheReferenceScanIsIncomplete) {
  EditorApp app;
  // The scan visits siblings last to first, so a three-element limit stops before the rule.
  ASSERT_TRUE(app.loadFromString(R"svg(<svg xmlns="http://www.w3.org/2000/svg">
      <style>#layer-1 { display: none }</style>
      <rect width="1" height="1"/><rect width="1" height="1"/>
      <rect width="1" height="1"/><rect width="1" height="1"/>
    </svg>)svg"));
  const std::string sourceBefore(app.document().document().source());

  std::string reason;
  EXPECT_FALSE(app.addLayer({.maxElements = 3}, &reason).has_value())
      << "an unscanned reference could capture any new id";
  EXPECT_THAT(reason, ::testing::HasSubstr("too large"));
  EXPECT_FALSE(app.flushFrame());
  EXPECT_EQ(std::string(app.document().document().source()), sourceBefore);
}

TEST(EditorAppTest, AddLayerChargesSelectorIdsToTheReferenceScan) {
  // One stylesheet names #layer-1 ... #layer-200 and 200 more stylesheets name nothing. Reading
  // the selector ids is charged to the scan, so a small limit refuses instead of checking every
  // stylesheet for every rejected candidate.
  std::string svg = R"svg(<svg xmlns="http://www.w3.org/2000/svg"><style>)svg";
  for (int i = 1; i <= 200; ++i) {
    svg += "#layer-" + std::to_string(i) + " { fill: red }\n";
  }
  svg += "</style>";
  for (int i = 0; i < 200; ++i) {
    svg += "<style/>";
  }
  svg += "</svg>";

  {
    EditorApp app;
    ASSERT_TRUE(app.loadFromString(svg));
    std::string reason;
    EXPECT_FALSE(app.addLayer({.maxCssComponents = 100}, &reason).has_value());
    EXPECT_THAT(reason, ::testing::HasSubstr("too large"));
  }
  {
    EditorApp app;
    ASSERT_TRUE(app.loadFromString(svg));
    const std::optional<svg::SVGElement> layer = app.addLayer();
    ASSERT_TRUE(layer.has_value());
    ASSERT_TRUE(app.flushFrame());
    EXPECT_EQ(layer->id(), "layer-201");
  }
}

TEST(EditorAppTest, AddLayerSkipsIdsThatIdAttributeSelectorsName) {
  // `[id="x"]` names an id as surely as `#x` does; with the `i` flag it names every case variant.
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(R"svg(<svg xmlns="http://www.w3.org/2000/svg">
      <style>
        [id="layer-1"] { display: none }
        rect[id=layer-2] { fill: red }
        [id="LAYER-3" i] { fill: blue }
      </style>
    </svg>)svg"));
  const std::optional<svg::SVGElement> layer = app.addLayer();
  ASSERT_TRUE(layer.has_value());
  ASSERT_TRUE(app.flushFrame());
  EXPECT_EQ(layer->id(), "layer-4");
}

TEST(EditorAppTest, AddLayerIsNotRefusedForLargePathData) {
  // Path data never holds a reference, so it does not count toward the attribute byte limit.
  std::string svg =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg"><use href="#layer-1"/><path d="M0 0)svg";
  for (int i = 0; i < 200; ++i) {
    svg += " L" + std::to_string(i) + " " + std::to_string(i % 7);
  }
  svg += R"svg("/></svg>)svg";

  EditorApp app;
  ASSERT_TRUE(app.loadFromString(svg));
  std::string reason;
  const std::optional<svg::SVGElement> layer = app.addLayer({.maxAttributeBytes = 64}, &reason);
  ASSERT_TRUE(layer.has_value()) << reason;
  ASSERT_TRUE(app.flushFrame());
  EXPECT_EQ(layer->id(), "layer-2") << "the dangling reference to layer-1 was still read";
}

TEST(EditorAppTest, AddLayerSkipsIdsThatDanglingReferencesName) {
  struct Case {
    const char* name;
    const char* svg;
  };
  // None of these documents has a `<g>` child, so the first candidate is `layer-1`, which each one
  // references without defining. Taking it would silently bind the new layer to that reference.
  const Case cases[] = {
      {"use href", R"svg(<svg xmlns="http://www.w3.org/2000/svg">
          <use id="ref" href="#layer-1"/></svg>)svg"},
      {"xlink:href", R"svg(<svg xmlns="http://www.w3.org/2000/svg"
          xmlns:xlink="http://www.w3.org/1999/xlink">
          <use id="ref" xlink:href="#layer-1"/></svg>)svg"},
      {"presentation attribute url()", R"svg(<svg xmlns="http://www.w3.org/2000/svg">
          <rect id="ref" width="4" height="4" fill="url(#layer-1)"/></svg>)svg"},
      {"style attribute url()", R"svg(<svg xmlns="http://www.w3.org/2000/svg">
          <rect id="ref" width="4" height="4" style="clip-path: url(#layer-1)"/></svg>)svg"},
      {"stylesheet id selector", R"svg(<svg xmlns="http://www.w3.org/2000/svg">
          <style>#layer-1 { fill: red; }</style><rect id="ref" width="4" height="4"/></svg>)svg"},
      {"stylesheet url()", R"svg(<svg xmlns="http://www.w3.org/2000/svg">
          <style>rect { mask: url(#layer-1); }</style>
          <rect id="ref" width="4" height="4"/></svg>)svg"},
      {"animation syncbase", R"svg(<svg xmlns="http://www.w3.org/2000/svg">
          <rect id="ref" width="4" height="4"><animate attributeName="x" to="5" dur="1s"
              begin="layer-1.end"/></rect></svg>)svg"},
  };
  for (const Case& testCase : cases) {
    SCOPED_TRACE(testCase.name);
    EditorApp app;
    ASSERT_TRUE(app.loadFromString(testCase.svg));

    const std::optional<svg::SVGElement> layer = app.addLayer();
    ASSERT_TRUE(layer.has_value());
    ASSERT_TRUE(app.flushFrame());

    EXPECT_EQ(layer->id(), "layer-2");
  }
}

TEST(EditorAppTest, DuplicateCopiesAboveTheOriginalAndRepointsInternalReferences) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(R"svg(<svg xmlns="http://www.w3.org/2000/svg">
      <defs>
        <style>#shape { opacity: 0.5; }</style>
        <linearGradient id="shared"><stop offset="0" stop-color="red"/></linearGradient>
      </defs>
      <g id="art">
        <linearGradient id="local"><stop offset="0" stop-color="blue"/></linearGradient>
        <rect id="shape" fill="url(#local)" stroke="url(#shared)" width="10" height="10"/>
      </g>
      <rect id="top" width="10" height="10"/>
    </svg>)svg"));
  const std::string sourceBefore(app.document().document().source());
  const std::optional<svg::SVGElement> art = app.document().document().querySelector("#art");
  ASSERT_TRUE(art.has_value());
  app.setSelection(*art);

  ASSERT_TRUE(app.duplicateSelection());
  ASSERT_TRUE(app.flushFrame());

  EXPECT_THAT(RootChildIds(app), ::testing::ElementsAre("", "art", "art_copy", "top"));
  EXPECT_THAT(ElementIds(app.selectedElements()), ::testing::ElementsAre("art_copy"));
  EXPECT_THAT(AttributeOf(app, "shape_copy", "fill"),
              ::testing::Optional(std::string("url(#local_copy)")))
      << "a reference to an id inside the copy follows the copy";
  EXPECT_THAT(AttributeOf(app, "shape_copy", "stroke"),
              ::testing::Optional(std::string("url(#shared)")))
      << "a reference to an element outside the copy stays";
  EXPECT_THAT(AttributeOf(app, "shape_copy", "style"),
              ::testing::Optional(::testing::HasSubstr("opacity: 0.5")))
      << "a renamed id selector is materialized through the normal undoable insertion";
  EXPECT_THAT(AttributeOf(app, "shape", "fill"), ::testing::Optional(std::string("url(#local)")));
  EXPECT_EQ(app.undoTimeline().entryCount(), 1u);
  EXPECT_THAT(app.undoTimeline().nextUndoLabel(),
              ::testing::Optional(std::string("Duplicate element")));

  app.undo();
  ASSERT_TRUE(app.flushFrame());
  EXPECT_EQ(app.document().document().source(), sourceBefore);
  EXPECT_THAT(ElementIds(app.selectedElements()), ::testing::ElementsAre("art"));
}

TEST(EditorAppTest, DuplicateSelectsCopiesWithTheirParsedAttributeState) {
  // A copy's root is built as its SVG type when it is inserted; the selected handle stays that
  // element and reads the state only a parse sets, such as an image's href and polygon points.
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(R"svg(<svg xmlns="http://www.w3.org/2000/svg">
      <image id="photo" width="2" height="2" href="data:image/png;base64,iVBORw0KGgo="/>
      <polygon id="shape" points="0,0 10,0 10,10"/>
    </svg>)svg"));
  const std::optional<svg::SVGElement> photo = app.document().document().querySelector("#photo");
  const std::optional<svg::SVGElement> shape = app.document().document().querySelector("#shape");
  ASSERT_TRUE(photo.has_value() && shape.has_value());
  app.setSelection(std::vector<svg::SVGElement>{*photo, *shape});

  ASSERT_TRUE(app.duplicateSelection());
  ASSERT_TRUE(app.flushFrame());

  const std::vector<svg::SVGElement> selected = app.selectedElements();
  ASSERT_EQ(ElementIds(selected), (std::vector<std::string>{"photo_copy", "shape_copy"}));
  ASSERT_TRUE(selected[0].isa<svg::SVGImageElement>());
  EXPECT_EQ(selected[0].cast<svg::SVGImageElement>().href(),
            RcString("data:image/png;base64,iVBORw0KGgo="));
  ASSERT_TRUE(selected[1].isa<svg::SVGPolygonElement>());
  EXPECT_EQ(selected[1].cast<svg::SVGPolygonElement>().points().size(), 3u);
}

TEST(EditorAppTest, DuplicateCopiesEachSelectedElementAboveItself) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kTrivialSvg));
  const std::optional<svg::SVGElement> r1 = app.document().document().querySelector("#r1");
  const std::optional<svg::SVGElement> r2 = app.document().document().querySelector("#r2");
  ASSERT_TRUE(r1.has_value());
  ASSERT_TRUE(r2.has_value());
  app.setSelection(std::vector<svg::SVGElement>{*r1, *r2});

  ASSERT_TRUE(app.duplicateSelection());
  ASSERT_TRUE(app.flushFrame());

  EXPECT_THAT(RootChildIds(app), ::testing::ElementsAre("r1", "r1_copy", "r2", "r2_copy"));
  EXPECT_THAT(ElementIds(app.selectedElements()), ::testing::ElementsAre("r1_copy", "r2_copy"));
  EXPECT_THAT(app.undoTimeline().nextUndoLabel(),
              ::testing::Optional(std::string("Duplicate elements")));
}

TEST(EditorAppTest, DuplicateRefusesLockedElementsAndTheRoot) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kTrivialSvg));
  std::optional<svg::SVGElement> r1 = app.document().document().querySelector("#r1");
  ASSERT_TRUE(r1.has_value());
  app.setElementLocked(*r1, true);
  ASSERT_TRUE(app.flushFrame());
  r1 = app.document().document().querySelector("#r1");
  ASSERT_TRUE(r1.has_value());
  const std::string sourceBefore(app.document().document().source());

  app.setSelection(*r1);
  EXPECT_FALSE(app.duplicateSelection());
  app.setSelection(app.document().document().svgElement());
  EXPECT_FALSE(app.duplicateSelection());

  EXPECT_FALSE(app.flushFrame());
  EXPECT_EQ(app.document().document().source(), sourceBefore);
}

TEST(EditorAppTest, DeletionDependentsCountsReferencesToTheDeletableSelection) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(R"svg(<svg xmlns="http://www.w3.org/2000/svg">
      <rect id="target" width="10" height="10"/>
      <use href="#target"/>
      <use href="#target" x="20"/>
    </svg>)svg"));
  const std::optional<svg::SVGElement> target = app.document().document().querySelector("#target");
  ASSERT_TRUE(target.has_value());

  EXPECT_EQ(app.deletionDependents(), (ElementDependents{.count = 0, .complete = true}));
  app.setSelection(*target);
  EXPECT_EQ(app.deletionDependents(), (ElementDependents{.count = 2, .complete = true}));
  app.setSelection(app.document().document().svgElement());
  EXPECT_EQ(app.deletionDependents(), (ElementDependents{.count = 0, .complete = true}))
      << "the document root is never deleted, so nothing depends on deleting it";
}

/// The ids an insertion target names, so a mismatch prints the container and position it chose.
struct InsertionIds {
  std::string parent;
  std::optional<std::string> reference;
};

void PrintTo(const InsertionIds& ids, std::ostream* os) {
  *os << "{parent #" << ids.parent << ", before "
      << (ids.reference.has_value() ? "#" + *ids.reference : std::string("nothing")) << "}";
}

std::optional<InsertionIds> InsertionIdsOf(const std::optional<InsertionTarget>& target) {
  if (!target.has_value()) {
    return std::nullopt;
  }
  InsertionIds ids{.parent = std::string(target->parent.id().str()), .reference = std::nullopt};
  if (target->referenceElement.has_value()) {
    ids.reference = std::string(target->referenceElement->id().str());
  }
  return ids;
}

/// Matches an insertion target whose container has the id \p parentId.
auto InsertsInto(std::string_view parentId) {
  return testing::Optional(testing::Field(&InsertionIds::parent, parentId));
}

/// One insertion-target scenario: a document, the selection and isolated group to set up, and
/// where a new element must go.
struct InsertionTargetCase {
  std::string_view name;
  std::string_view svg;
  std::optional<std::string_view> selectedId;
  std::optional<std::string_view> isolatedGroupId;
  std::string_view expectedParentId;
  std::optional<std::string_view> expectedReferenceId;
};

void PrintTo(const InsertionTargetCase& testCase, std::ostream* os) {
  *os << testCase.name;
}

class InsertionTargetTest : public ::testing::TestWithParam<InsertionTargetCase> {};

TEST_P(InsertionTargetTest, ChoosesContainerAndPaintOrderPosition) {
  const InsertionTargetCase& testCase = GetParam();
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(testCase.svg));
  svg::SVGDocument& document = app.document().document();
  const auto byId = [&document](std::string_view id) {
    const std::optional<svg::SVGElement> element = document.querySelector("#" + std::string(id));
    EXPECT_THAT(element, testing::Ne(std::nullopt)) << "no element #" << id;
    return element;
  };
  if (testCase.isolatedGroupId.has_value()) {
    ASSERT_TRUE(app.enterGroupEdit(*byId(*testCase.isolatedGroupId)));
  }
  if (testCase.selectedId.has_value()) {
    app.setSelection(*byId(*testCase.selectedId));
  }

  EXPECT_THAT(InsertionIdsOf(app.insertionTarget()),
              testing::Optional(testing::AllOf(
                  testing::Field(&InsertionIds::parent, testCase.expectedParentId),
                  testing::Field(&InsertionIds::reference, testCase.expectedReferenceId))));
}

constexpr std::string_view kLayeredSvg = R"svg(<svg id="root" xmlns="http://www.w3.org/2000/svg">
    <rect id="loose" width="10" height="10"/>
    <g id="back"><rect id="b1" width="10" height="10"/><rect id="b2" width="10" height="10"/></g>
    <g id="front"><rect id="f1" width="10" height="10"/></g>
    <g id="locked" data-donner-locked="true"><rect id="l1" width="10" height="10"/></g>
    <g id="hidden" display="none"><rect id="h1" width="10" height="10"/></g>
    <g id="invisible" visibility="hidden"/>
  </svg>)svg";

INSTANTIATE_TEST_SUITE_P(
    EditorAppTest, InsertionTargetTest,
    ::testing::Values(
        InsertionTargetCase{.name = "NoSelectionUsesTopmostUnlockedVisibleLayer",
                            .svg = kLayeredSvg,
                            .expectedParentId = "front"},
        InsertionTargetCase{.name = "SelectionInLayerGoesDirectlyAboveIt",
                            .svg = kLayeredSvg,
                            .selectedId = "b1",
                            .expectedParentId = "back",
                            .expectedReferenceId = "b2"},
        InsertionTargetCase{.name = "SelectedLayerReceivesTheElementOnTop",
                            .svg = kLayeredSvg,
                            .selectedId = "back",
                            .expectedParentId = "back"},
        InsertionTargetCase{.name = "SelectedRootChildGoesDirectlyAboveItInRoot",
                            .svg = kLayeredSvg,
                            .selectedId = "loose",
                            .expectedParentId = "root",
                            .expectedReferenceId = "back"},
        InsertionTargetCase{.name = "SelectionInLockedLayerFallsBackToTopmostUsableLayer",
                            .svg = kLayeredSvg,
                            .selectedId = "l1",
                            .expectedParentId = "front"},
        InsertionTargetCase{.name = "IsolatedGroupWinsOverSelectionLayer",
                            .svg = kLayeredSvg,
                            .selectedId = "f1",
                            .isolatedGroupId = "back",
                            .expectedParentId = "back"},
        InsertionTargetCase{.name = "IsolatedGroupPlacesAboveTheSelectedChild",
                            .svg = kLayeredSvg,
                            .selectedId = "b1",
                            .isolatedGroupId = "back",
                            .expectedParentId = "back",
                            .expectedReferenceId = "b2"},
        InsertionTargetCase{.name = "NoUsableLayerUsesRoot",
                            .svg = R"svg(<svg id="root" xmlns="http://www.w3.org/2000/svg">
                <rect id="r" width="10" height="10"/>
                <g id="locked" data-donner-locked="true"/>
              </svg>)svg",
                            .expectedParentId = "root"}),
    [](const ::testing::TestParamInfo<InsertionTargetCase>& info) {
      return std::string(info.param.name);
    });

TEST(EditorAppTest, InsertionTargetMapsTheLayerUserSpaceToDocumentSpace) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(R"svg(<svg id="root" xmlns="http://www.w3.org/2000/svg">
      <g id="layer" transform="translate(10 20) scale(2)"/>
    </svg>)svg"));

  const std::optional<InsertionTarget> target = app.insertionTarget();

  ASSERT_THAT(InsertionIdsOf(target), InsertsInto("layer"));
  EXPECT_THAT(target->documentFromParent.transformPosition(Vector2d(5, 5)), Vector2Near(20, 30));
}

TEST(EditorAppTest, InsertionTargetRefusesALockedRootAndADegenerateLayer) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" data-donner-locked="true"/>)svg"));
  EXPECT_THAT(InsertionIdsOf(app.insertionTarget()), testing::Eq(std::nullopt))
      << "a locked root accepts no new artwork";

  ASSERT_TRUE(app.loadFromString(R"svg(<svg xmlns="http://www.w3.org/2000/svg">
      <g transform="scale(0)"/>
    </svg>)svg"));
  EXPECT_THAT(InsertionIdsOf(app.insertionTarget()), testing::Eq(std::nullopt))
      << "a layer that collapses to a point has no user space to draw in";
}

// Editing a `<use>` definition in place draws into the definition, and the target's transform
// carries the instance placement, so new artwork lands under the pointer on the instance.
TEST(EditorAppTest, InsertionTargetInUseEditMapsThroughTheInstance) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(R"svg(<svg id="root" xmlns="http://www.w3.org/2000/svg">
      <defs><g id="definition" transform="translate(5 0)"><rect id="r" width="10" height="10"/></g></defs>
      <use id="instance" href="#definition" x="30" y="40"/>
    </svg>)svg"));
  const auto instance = app.document().document().querySelector("#instance");
  ASSERT_THAT(instance, testing::Ne(std::nullopt));
  ASSERT_TRUE(app.enterUseEdit(*instance));

  const std::optional<InsertionTarget> target = app.insertionTarget();

  ASSERT_THAT(InsertionIdsOf(target), InsertsInto("definition"));
  EXPECT_THAT(target->documentFromParent.transformPosition(Vector2d(1, 2)), Vector2Near(36, 42));
}

// The instance's own transform applies after its x/y offset and the definition's transform, so a
// rotated and scaled instance shows a reversed composition.
TEST(EditorAppTest, InsertionTargetInUseEditMapsThroughARotatedScaledInstance) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(R"svg(<svg id="root" xmlns="http://www.w3.org/2000/svg">
      <defs><g id="definition" transform="translate(5 0)"><rect id="r" width="10" height="10"/></g></defs>
      <use id="instance" href="#definition" x="30" y="40" transform="rotate(90) scale(2)"/>
    </svg>)svg"));
  const auto instance = app.document().document().querySelector("#instance");
  ASSERT_THAT(instance, testing::Ne(std::nullopt));
  ASSERT_TRUE(app.enterUseEdit(*instance));

  const std::optional<InsertionTarget> target = app.insertionTarget();

  ASSERT_THAT(InsertionIdsOf(target), InsertsInto("definition"));
  // (1, 2) + (5, 0) + (30, 40) = (36, 42), scaled to (72, 84), rotated a quarter turn.
  EXPECT_THAT(target->documentFromParent.transformPosition(Vector2d(1, 2)), Vector2Near(-84, 72));
}

// The definition of a `<use>` that names a single shape cannot take children.
TEST(EditorAppTest, InsertionTargetRefusesAUseDefinitionThatIsNotAContainer) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(R"svg(<svg id="root" xmlns="http://www.w3.org/2000/svg">
      <defs><rect id="definition" width="10" height="10"/></defs>
      <use id="instance" href="#definition" x="30" y="40"/>
    </svg>)svg"));
  const auto instance = app.document().document().querySelector("#instance");
  ASSERT_THAT(instance, testing::Ne(std::nullopt));
  ASSERT_TRUE(app.enterUseEdit(*instance));

  EXPECT_THAT(InsertionIdsOf(app.insertionTarget()), testing::Eq(std::nullopt));
}

// New artwork never goes into a layer or an isolated group whose content would not be seen.
TEST(EditorAppTest, InsertionTargetSkipsInvisibleContainers) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(R"svg(<svg id="root" xmlns="http://www.w3.org/2000/svg">
      <g id="back"/>
      <g id="transparent" opacity="0"/>
    </svg>)svg"));
  EXPECT_THAT(InsertionIdsOf(app.insertionTarget()), InsertsInto("back"))
      << "a fully transparent layer is skipped";

  ASSERT_TRUE(app.loadFromString(R"svg(<svg id="root" xmlns="http://www.w3.org/2000/svg">
      <g id="hidden" visibility="hidden"><g id="inner"/></g>
    </svg>)svg"));
  const auto inner = app.document().document().querySelector("#inner");
  ASSERT_THAT(inner, testing::Ne(std::nullopt));
  ASSERT_TRUE(app.enterGroupEdit(*inner));
  EXPECT_THAT(InsertionIdsOf(app.insertionTarget()), testing::Eq(std::nullopt))
      << "an isolated group that is not painted";
}

// `display: none` is not inherited, but it removes the whole subtree from rendering, so an isolated
// group under such an ancestor accepts no new artwork. `visibility` is inherited and a child may
// override it, so the container's own computed value decides.
TEST(EditorAppTest, InsertionTargetRefusesAnIsolatedGroupUnderAnUndisplayedAncestor) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(R"svg(<svg id="root" xmlns="http://www.w3.org/2000/svg">
      <g id="off" display="none"><g id="inner"/></g>
    </svg>)svg"));
  const auto inner = app.document().document().querySelector("#inner");
  ASSERT_THAT(inner, testing::Ne(std::nullopt));
  ASSERT_TRUE(app.enterGroupEdit(*inner));
  EXPECT_THAT(InsertionIdsOf(app.insertionTarget()), testing::Eq(std::nullopt))
      << "the ancestor suppresses the subtree";

  ASSERT_TRUE(app.loadFromString(R"svg(<svg id="root" xmlns="http://www.w3.org/2000/svg">
      <g id="hidden" visibility="hidden"><g id="shown" visibility="visible"/></g>
    </svg>)svg"));
  const auto shown = app.document().document().querySelector("#shown");
  ASSERT_THAT(shown, testing::Ne(std::nullopt));
  ASSERT_TRUE(app.enterGroupEdit(*shown));
  EXPECT_THAT(InsertionIdsOf(app.insertionTarget()), InsertsInto("shown"))
      << "a visible group under a hidden one paints its children";
}

TEST(EditorAppTest, PasteErrorLastsUntilAPasteOrALoadSucceeds) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kTrivialSvg));
  const auto paste = [&app](std::string_view fill) {
    ShapeClipboardPayload payload;
    payload.svgFragment = "<rect id=\"copy\" fill=\"" + std::string(fill) + "\" width=\"9\"/>";
    payload.sourceElementIds = {"copy"};
    app.applyMutation(EditorCommand::PasteShapesCommand(std::move(payload)));
    std::ignore = app.flushFrame();
  };

  paste("url(#first)");
  EXPECT_THAT(app.pasteError(), testing::HasSubstr("'#first'"));
  paste("url(#second)");
  EXPECT_THAT(app.pasteError(), testing::HasSubstr("'#second'"));
  std::ignore = app.flushFrame();
  EXPECT_THAT(app.pasteError(), testing::HasSubstr("'#second'"));
  paste("red");
  EXPECT_THAT(app.pasteError(), testing::IsEmpty());

  paste("url(#third)");
  EXPECT_FALSE(app.loadFromString("<svg"));
  EXPECT_THAT(app.pasteError(), testing::HasSubstr("'#third'"));
  ASSERT_TRUE(app.loadFromString(kTrivialSvg));
  EXPECT_THAT(app.pasteError(), testing::IsEmpty());
}

TEST(EditorAppTest, InsertionTargetIsEmptyWithoutADocument) {
  EditorApp app;
  EXPECT_THAT(InsertionIdsOf(app.insertionTarget()), testing::Eq(std::nullopt));
}

}  // namespace
}  // namespace donner::editor
