#include "donner/editor/SelectionAabb.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <array>
#include <cmath>

#include "donner/base/MathUtils.h"
#include "donner/base/tests/BaseTestUtils.h"
#include "donner/base/tests/ParseResultTestUtils.h"
#include "donner/editor/EditorApp.h"
#include "donner/editor/SelectTool.h"
#include "donner/svg/DocumentState.h"
#include "donner/svg/SVG.h"
#include "donner/svg/SVGGraphicsElement.h"
#include "donner/svg/SVGRectElement.h"
#include "donner/svg/SVGUseElement.h"

namespace donner::editor {
namespace {

constexpr std::string_view kTwoRectSvg =
    R"svg(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
            <rect id="r1" x="20"  y="20"  width="40" height="40" fill="red"/>
            <rect id="r2" x="140" y="140" width="20" height="30" fill="blue"/>
          </svg>)svg";

auto BoxFromXYWHIs(double x, double y, double width, double height) {
  return BoxEq(Vector2d(x, y), Vector2d(x + width, y + height));
}

auto BoxNear(const Box2d& expected, double tolerance) {
  return BoxEq(Vector2Eq(testing::DoubleNear(expected.topLeft.x, tolerance),
                         testing::DoubleNear(expected.topLeft.y, tolerance)),
               Vector2Eq(testing::DoubleNear(expected.bottomRight.x, tolerance),
                         testing::DoubleNear(expected.bottomRight.y, tolerance)));
}

TEST(SelectionAabbTest, CollectorsPreserveDocumentOrderAndPerKindLeafBoundaries) {
  ParseWarningSink warnings;
  constexpr std::string_view kSvg = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg">
      <image id="first-image"><rect id="shape-in-image"/><text id="text-in-image"/></image>
      <g>
        <text id="first-text">
          <tspan><rect id="shape-in-text"/><text id="nested-text"/></tspan>
          <image id="image-in-text"/>
        </text>
        <rect id="outer-shape">
          <rect id="nested-shape"/><text id="text-in-shape"/><image id="image-in-shape"/>
        </rect>
        <defs><text id="defined-text"/><rect id="defined-shape"/><image id="defined-image"/></defs>
        <symbol id="symbol"><text/><rect/><image/></symbol>
      </g>
      <text id="last-text"/>
      <image id="last-image"/>
      <rect id="last-shape"/>
    </svg>)svg";
  auto parsed = svg::parser::SVGParser::ParseSVG(kSvg, warnings);
  ASSERT_THAT(parsed, NoParseError());
  svg::SVGDocument& document = parsed.result();
  document.setThreadingMode(svg::ThreadingMode::ConcurrentDom);
  const svg::SVGElement root = document.svgElement();

  const auto hasId = [](const char* id) {
    return testing::Property("id", &svg::SVGElement::id, id);
  };
  EXPECT_THAT(CollectRenderableGeometry(root),
              testing::ElementsAre(hasId("shape-in-image"), hasId("shape-in-text"),
                                   hasId("outer-shape"), hasId("last-shape")));
  EXPECT_THAT(CollectRenderableTextRoots(root),
              testing::ElementsAre(hasId("first-text"), hasId("last-text")));
  EXPECT_THAT(CollectRenderableImages(root),
              testing::ElementsAre(hasId("first-image"), hasId("last-image")));

  const auto symbol = document.querySelector("#symbol");
  ASSERT_THAT(symbol, testing::Optional(testing::_));
  EXPECT_THAT(CollectRenderableGeometry(*symbol), testing::IsEmpty());
  EXPECT_THAT(CollectRenderableTextRoots(*symbol), testing::IsEmpty());
  EXPECT_THAT(CollectRenderableImages(*symbol), testing::IsEmpty());
}

TEST(SelectionAabbTest, CollectorsRejectRootsWithoutXmlComponents) {
  svg::SVGDocument document;
  EXPECT_THAT(CollectRenderableGeometry(svg::SVGRectElement::Create(document)), testing::IsEmpty());
  EXPECT_THAT(CollectRenderableTextRoots(svg::SVGTextElement::Create(document)),
              testing::IsEmpty());
  EXPECT_THAT(CollectRenderableImages(svg::SVGImageElement::Create(document)), testing::IsEmpty());
}

TEST(SelectionAabbTest, SnapshotSelectionWorldBoundsSkipsNonGeometryWithoutBounds) {
  constexpr std::string_view kMixedSvg =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
              <g id="group"><title>label</title></g>
              <rect id="rect" x="10" y="15" width="20" height="25" fill="red"/>
            </svg>)svg";

  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kMixedSvg));
  auto group = app.document().document().querySelector("#group");
  auto rect = app.document().document().querySelector("#rect");
  ASSERT_TRUE(group.has_value());
  ASSERT_TRUE(rect.has_value());

  const std::vector<svg::SVGElement> selection = {*group, *rect};
  const std::vector<Box2d> bounds =
      SnapshotSelectionWorldBounds(std::span<const svg::SVGElement>(selection));

  EXPECT_THAT(bounds, testing::ElementsAre(BoxFromXYWHIs(10.0, 15.0, 20.0, 25.0)));
}

TEST(SelectionAabbTest, TransformedSnapshotCombinesSourceAndInstanceRotationBeforeAabb) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="200" height="200">
      <rect id="target" width="20" height="20" transform="rotate(45)"/>
    </svg>)svg"));
  const auto target = app.document().document().querySelector("#target");
  ASSERT_THAT(target, testing::Ne(std::nullopt));
  const std::array<svg::SVGElement, 1> selection{*target};

  const auto bounds = SnapshotSelectionWorldBoundsTransformed(
      selection, Transform2d::Rotate(-MathConstants<double>::kPi / 4.0));

  ASSERT_THAT(bounds, testing::SizeIs(1));
  EXPECT_NEAR(bounds.front().width(), 20.0, 1e-6);
  EXPECT_NEAR(bounds.front().height(), 20.0, 1e-6);
}

TEST(SelectionAabbTest, UseSnapshotUsesNestedOccurrenceGeometryBeforeAabb) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="200" height="200">
      <defs>
        <rect id="tile" width="20" height="20" transform="rotate(45)"/>
        <g id="definition"><use id="nested" href="#tile"/></g>
      </defs>
      <use id="instance" href="#definition" transform="rotate(-45)"/>
    </svg>)svg"));
  const auto nested = app.document().document().querySelector("#nested");
  const auto instance = app.document().document().querySelector("#instance");
  ASSERT_THAT(nested, testing::Ne(std::nullopt));
  ASSERT_THAT(instance, testing::Ne(std::nullopt));
  const auto reference = instance->cast<svg::SVGUseElement>().instanceReference();
  ASSERT_THAT(reference, testing::Ne(std::nullopt));
  const std::array<svg::SVGElement, 1> selection{*nested};

  const auto bounds = SnapshotSelectionWorldBoundsForUse(
      selection, instance->cast<svg::SVGGraphicsElement>(), reference->instanceFromSource);

  ASSERT_THAT(bounds, testing::SizeIs(1));
  EXPECT_NEAR(bounds.front().width(), 20.0, 1e-6);
  EXPECT_NEAR(bounds.front().height(), 20.0, 1e-6);
}

TEST(SelectionAabbTest, SymbolGeometryExistsOnlyThroughItsUseOccurrence) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="200" height="120">
      <defs>
        <symbol id="badge" viewBox="0 0 10 10">
          <rect width="10" height="10"/>
          <defs><rect width="100" height="100"/></defs>
        </symbol>
      </defs>
      <use id="instance" href="#badge" x="20" y="30" width="40" height="20"/>
    </svg>)svg"));
  const auto symbol = app.document().document().querySelector("#badge");
  const auto instance = app.document().document().querySelector("#instance");
  ASSERT_THAT(symbol, testing::Optional(testing::_));
  ASSERT_THAT(instance, testing::Optional(testing::_));
  EXPECT_THAT(CollectRenderableGeometry(*symbol), testing::IsEmpty());

  const auto reference = instance->cast<svg::SVGUseElement>().instanceReference();
  ASSERT_THAT(reference, testing::Optional(testing::_));
  const std::array<svg::SVGElement, 1> selection{reference->source};
  const auto bounds = SnapshotSelectionWorldBoundsForUse(
      selection, instance->cast<svg::SVGGraphicsElement>(), reference->instanceFromSource);

  ASSERT_THAT(bounds, testing::SizeIs(1));
  EXPECT_THAT(bounds.front(), BoxFromXYWHIs(30.0, 30.0, 20.0, 20.0));
}

TEST(SelectionAabbTest, XrayOutlinePreservesSymbolOccurrenceSilhouette) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="200" height="120">
      <defs>
        <symbol id="badge" viewBox="0 0 10 10">
          <path d="M0 10 L5 0 L10 10 Z"/>
          <defs><rect x="-100" y="-100" width="200" height="200"/></defs>
        </symbol>
      </defs>
      <use id="instance" href="#badge" x="20" y="30" width="40" height="20"/>
    </svg>)svg"));
  const auto instance = app.document().document().querySelector("#instance");
  ASSERT_THAT(instance, testing::Optional(testing::_));

  const Path outline = SnapshotXrayOutlineForUse(instance->cast<svg::SVGUseElement>());
  EXPECT_TRUE(outline.isInside({40.0, 40.0}));
  EXPECT_FALSE(outline.isInside({31.0, 31.0}));
  EXPECT_FALSE(outline.isInside({100.0, 100.0}));
}

TEST(SelectionAabbTest, XrayOutlinePreservesOrdinaryUseSilhouette) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="200" height="120">
      <defs><circle id="dot" cx="10" cy="10" r="10"/></defs>
      <use id="instance" href="#dot" x="40" y="20" transform="scale(2)"/>
    </svg>)svg"));
  const auto instance = app.document().document().querySelector("#instance");
  ASSERT_THAT(instance, testing::Optional(testing::_));

  const Path outline = SnapshotXrayOutlineForUse(instance->cast<svg::SVGUseElement>());
  EXPECT_TRUE(outline.isInside({100.0, 60.0}));
  EXPECT_FALSE(outline.isInside({81.0, 41.0}));
}

TEST(SelectionAabbTest, IsolatedXrayHitUsesItsRenderedSizeAndExcludesSiblings) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="240" height="160">
      <defs><g id="art"><g id="tileGroup"><rect id="tile" width="1em" height="1em"/></g>
        <rect id="other" x="80" width="8" height="8"/></g></defs>
      <use id="large" href="#art" x="10" y="20" font-size="40"/>
      <use id="small" href="#art" x="10" y="100" font-size="12"/>
    </svg>)svg"));
  auto& doc = app.document().document();
  const auto use = doc.querySelector("#large")->cast<svg::SVGUseElement>();
  const auto reference = use.instanceReference();
  ASSERT_THAT(reference, testing::Optional(testing::_));
  for (const auto* id : {"#tile", "#tileGroup"}) {
    SCOPED_TRACE(id);
    const auto source = doc.querySelector(id);
    ASSERT_THAT(source, testing::Optional(testing::_));
    const auto outline = SnapshotXrayOutlineForOccurrence(use.cast<svg::SVGGraphicsElement>(),
                                                          *source, reference->instanceFromSource);
    EXPECT_THAT(outline.bounds(), BoxFromXYWHIs(10, 20, 40, 40));
  }
}

TEST(SelectionAabbTest, UseSnapshotUsesOccurrenceResolvedGeometry) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="300" height="160">
      <defs>
        <g id="tile" transform="scale(2)">
          <rect id="unit" width="1em" height="1em"/>
        </g>
      </defs>
      <g transform="translate(10 20)">
        <use id="small" href="#tile" font-size="10"/>
      </g>
      <g transform="translate(100 20) scale(2)">
        <use id="large" href="#tile" font-size="20"/>
      </g>
    </svg>)svg"));
  const auto source = app.document().document().querySelector("#unit");
  const auto small = app.document().document().querySelector("#small");
  const auto large = app.document().document().querySelector("#large");
  ASSERT_THAT(source, testing::Optional(testing::_));
  ASSERT_THAT(small, testing::Optional(testing::_));
  ASSERT_THAT(large, testing::Optional(testing::_));

  const auto snapshotForUse = [](const svg::SVGElement& element) {
    const auto use = element.cast<svg::SVGUseElement>();
    const auto reference = use.instanceReference();
    EXPECT_THAT(reference, testing::Optional(testing::_));
    if (!reference) {
      return std::vector<Box2d>();
    }
    const std::array<svg::SVGElement, 1> selection{reference->source};
    return SnapshotSelectionWorldBoundsForUse(selection, use.cast<svg::SVGGraphicsElement>(),
                                              reference->instanceFromSource);
  };

  const auto smallBounds = snapshotForUse(*small);
  const auto largeBounds = snapshotForUse(*large);
  const std::array<svg::SVGElement, 1> sourceSelection{*source};
  const auto sourceBounds = SnapshotSelectionWorldBounds(sourceSelection);
  ASSERT_THAT(smallBounds, testing::SizeIs(1));
  ASSERT_THAT(largeBounds, testing::SizeIs(1));
  ASSERT_THAT(sourceBounds, testing::SizeIs(1));
  EXPECT_THAT(smallBounds.front(), BoxFromXYWHIs(10.0, 20.0, 20.0, 20.0));
  EXPECT_THAT(largeBounds.front(), BoxFromXYWHIs(100.0, 20.0, 80.0, 80.0));
  EXPECT_DOUBLE_EQ(sourceBounds.front().width(), 24.0);
  EXPECT_DOUBLE_EQ(sourceBounds.front().height(), 24.0);
}

TEST(SelectionAabbTest, UseSnapshotBindsStyleToEachRepeatedOccurrence) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="200" height="100">
      <defs>
        <rect id="unit" width="10" height="10"/>
        <g id="cluster">
          <use href="#unit" transform="translate(10 0)" stroke="black" stroke-width="2"/>
          <use href="#unit" transform="translate(40 0)" stroke="black" stroke-width="10"/>
        </g>
      </defs>
      <use id="instance" href="#cluster" x="20" y="20"/>
    </svg>)svg"));
  const auto source = app.document().document().querySelector("#unit");
  const auto instance = app.document().document().querySelector("#instance");
  ASSERT_THAT(source, testing::Optional(testing::_));
  ASSERT_THAT(instance, testing::Optional(testing::_));
  auto use = instance->cast<svg::SVGUseElement>();
  const auto reference = use.instanceReference();
  ASSERT_THAT(reference, testing::Optional(testing::_));

  const std::array<svg::SVGElement, 1> selection{*source};
  const auto bounds = SnapshotSelectionWorldBoundsForUse(
      selection, use.cast<svg::SVGGraphicsElement>(), reference->instanceFromSource);
  ASSERT_THAT(bounds, testing::ElementsAre(BoxFromXYWHIs(29.0, 15.0, 46.0, 20.0)));

  const std::array<svg::SVGElement, 2> duplicateRequest{*source, *source};
  svg::DonnerController controller(use.ownerDocument());
  const auto occurrences =
      controller.occurrenceGeometries(use.cast<svg::SVGGraphicsElement>(), duplicateRequest);
  ASSERT_THAT(occurrences, testing::ElementsAre(testing::SizeIs(2), testing::SizeIs(2)));
  for (const auto& duplicate : occurrences) {
    std::vector<double> widths;
    for (const auto& occurrence : duplicate) {
      widths.push_back(occurrence.style.strokeWidth);
    }
    EXPECT_THAT(widths, testing::UnorderedElementsAre(2.0, 10.0));
  }
}

TEST(SelectionAabbTest, UseSnapshotRetainsDirectAndNestedOccurrencesOfOneSource) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="200" height="100">
      <defs>
        <g id="mixed" stroke="black" stroke-width="2">
          <rect id="unit" width="10" height="10"/>
          <use href="#unit" transform="translate(40 0)" stroke-width="10"/>
        </g>
      </defs>
      <use id="instance" href="#mixed" x="20" y="20"/>
    </svg>)svg"));
  const auto source = app.document().document().querySelector("#unit");
  const auto instance = app.document().document().querySelector("#instance");
  ASSERT_THAT(source, testing::Optional(testing::_));
  ASSERT_THAT(instance, testing::Optional(testing::_));
  auto use = instance->cast<svg::SVGUseElement>();
  const auto reference = use.instanceReference();
  ASSERT_THAT(reference, testing::Optional(testing::_));

  const std::array<svg::SVGElement, 1> selection{*source};
  EXPECT_THAT(SnapshotSelectionWorldBoundsForUse(selection, use.cast<svg::SVGGraphicsElement>(),
                                                 reference->instanceFromSource),
              testing::ElementsAre(BoxFromXYWHIs(19.0, 15.0, 56.0, 20.0)));

  svg::DonnerController controller(use.ownerDocument());
  const auto occurrences =
      controller.occurrenceGeometries(use.cast<svg::SVGGraphicsElement>(), selection);
  ASSERT_THAT(occurrences, testing::ElementsAre(testing::SizeIs(2)));
  EXPECT_THAT((std::vector<double>{occurrences[0][0].style.strokeWidth,
                                   occurrences[0][1].style.strokeWidth}),
              testing::UnorderedElementsAre(2.0, 10.0));
}

TEST(SelectionAabbTest, UseSnapshotMeasuresTextWithOccurrenceFontSize) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="400" height="120">
      <defs><text id="label" x="0" y="50">MMMM</text></defs>
      <use id="instance" href="#label" x="20" font-size="40"/>
    </svg>)svg"));
  const auto label = app.document().document().querySelector("#label");
  const auto instance = app.document().document().querySelector("#instance");
  ASSERT_THAT(label, testing::Ne(std::nullopt));
  ASSERT_THAT(instance, testing::Ne(std::nullopt));
  const auto reference = instance->cast<svg::SVGUseElement>().instanceReference();
  ASSERT_THAT(reference, testing::Ne(std::nullopt));
  const std::array<svg::SVGElement, 1> selection{*label};

  const auto occurrence = SnapshotSelectionWorldBoundsForUse(
      selection, instance->cast<svg::SVGGraphicsElement>(), reference->instanceFromSource);
  const auto authored = SnapshotSelectionWorldBounds(selection);

  ASSERT_THAT(occurrence, testing::SizeIs(1));
  ASSERT_THAT(authored, testing::SizeIs(1));
  EXPECT_GT(occurrence.front().width(), authored.front().width() * 2.0);
  EXPECT_GT(occurrence.front().height(), authored.front().height() * 2.0);
}

TEST(SelectionAabbTest, UseSnapshotUsesOccurrenceInheritedStroke) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="200" height="100">
      <defs><g id="shape"><g><rect id="target" width="20" height="10" fill="none"/></g></g></defs>
      <use id="instance" href="#shape" x="40" stroke="black" stroke-width="2em"
           font-size="10"/>
    </svg>)svg"));
  const auto target = app.document().document().querySelector("#target");
  const auto instance = app.document().document().querySelector("#instance");
  ASSERT_THAT(target, testing::Ne(std::nullopt));
  ASSERT_THAT(instance, testing::Ne(std::nullopt));
  const auto reference = instance->cast<svg::SVGUseElement>().instanceReference();
  ASSERT_THAT(reference, testing::Ne(std::nullopt));
  const std::array<svg::SVGElement, 1> selection{*target};

  EXPECT_THAT(
      SnapshotSelectionWorldBoundsForUse(selection, instance->cast<svg::SVGGraphicsElement>(),
                                         reference->instanceFromSource),
      testing::ElementsAre(BoxFromXYWHIs(30, -10, 40, 30)));
}

TEST(SelectionAabbTest, UseSnapshotPreservesOccurrenceNoStrokeAndNonScalingStroke) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="200" height="200">
      <defs><g id="shape">
        <rect id="scaling" width="20" height="10" fill="none"/>
        <rect id="non-scaling" y="30" width="20" height="10" fill="none"
              vector-effect="non-scaling-stroke"/>
        <rect id="no-stroke" y="60" width="20" height="10" fill="none" stroke="none"/>
      </g></defs>
      <g stroke="black" stroke-width="8">
        <use id="instance" href="#shape" transform="matrix(2 0 0 2 40 0)"/>
      </g>
    </svg>)svg"));
  const auto instance = app.document().document().querySelector("#instance");
  const auto scaling = app.document().document().querySelector("#scaling");
  const auto nonScaling = app.document().document().querySelector("#non-scaling");
  const auto noStroke = app.document().document().querySelector("#no-stroke");
  ASSERT_THAT(instance, testing::Ne(std::nullopt));
  ASSERT_THAT(scaling, testing::Ne(std::nullopt));
  ASSERT_THAT(nonScaling, testing::Ne(std::nullopt));
  ASSERT_THAT(noStroke, testing::Ne(std::nullopt));
  const auto reference = instance->cast<svg::SVGUseElement>().instanceReference();
  ASSERT_THAT(reference, testing::Ne(std::nullopt));
  const auto use = instance->cast<svg::SVGGraphicsElement>();
  const auto boundsFor = [&](const svg::SVGElement& target) {
    const std::array<svg::SVGElement, 1> selection{target};
    return SnapshotSelectionWorldBoundsForUse(selection, use, reference->instanceFromSource);
  };

  EXPECT_THAT(boundsFor(*scaling), testing::ElementsAre(BoxFromXYWHIs(32, -8, 56, 36)));
  EXPECT_THAT(boundsFor(*nonScaling), testing::ElementsAre(BoxFromXYWHIs(36, 56, 48, 28)));
  EXPECT_THAT(boundsFor(*noStroke), testing::ElementsAre(BoxFromXYWHIs(40, 120, 40, 20)));
}

TEST(SelectionAabbTest, OccurrenceStyleLookupRejectsElementFromAnotherDocument) {
  EditorApp app;
  EditorApp other;
  ASSERT_TRUE(app.loadFromString(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg"><defs><rect id="target" width="10" height="10"/></defs>
      <use id="instance" href="#target" stroke="black"/></svg>)svg"));
  ASSERT_TRUE(other.loadFromString(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg"><rect id="foreign" width="10" height="10"/></svg>)svg"));
  const auto instance = app.document().document().querySelector("#instance");
  const auto foreign = other.document().document().querySelector("#foreign");
  ASSERT_THAT(instance, testing::Ne(std::nullopt));
  ASSERT_THAT(foreign, testing::Ne(std::nullopt));
  ASSERT_THAT(instance->cast<svg::SVGUseElement>().instanceReference(), testing::Ne(std::nullopt));
  const std::array<svg::SVGElement, 1> elements{*foreign};

  svg::DonnerController controller(app.document().document());
  EXPECT_THAT(
      controller.occurrenceComputedStyles(instance->cast<svg::SVGGraphicsElement>(), elements),
      testing::ElementsAre(testing::Not(testing::Optional(testing::_))));
}

TEST(SelectionAabbTest, SnapshotBoundsFollowNestedUseAndSymbolViewport) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="200" height="200">
      <defs>
        <symbol id="tile" viewBox="0 0 10 10"><rect x="2" y="1" width="4" height="5"/></symbol>
        <g id="group"><use href="#tile" width="20" height="20"/></g>
      </defs>
      <g transform="translate(10 20)"><use id="instance" x="40" y="10" href="#group"/></g>
    </svg>)svg"));
  const auto instance = app.document().document().querySelector("#instance");
  ASSERT_THAT(instance, testing::Ne(std::nullopt));
  const std::array selection{*instance};
  EXPECT_THAT(SnapshotSelectionWorldBounds(selection),
              testing::ElementsAre(BoxFromXYWHIs(54, 32, 8, 10)));
}

TEST(SelectionAabbTest, SnapshotBoundsAllowConcurrentDom) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kTwoRectSvg));
  app.document().document().setThreadingMode(svg::ThreadingMode::ConcurrentDom);

  auto rect = app.document().document().querySelector("#r1");
  ASSERT_TRUE(rect.has_value());
  const std::vector<svg::SVGElement> selection = {*rect};

  const std::vector<Box2d> bounds =
      SnapshotSelectionWorldBounds(std::span<const svg::SVGElement>(selection));

  EXPECT_THAT(bounds, testing::ElementsAre(BoxFromXYWHIs(20.0, 20.0, 40.0, 40.0)));
}

TEST(SelectionAabbTest, SnapshotWorldBoundsRejectsSourcelessElements) {
  svg::SVGDocument document;
  const svg::SVGElement root = document.svgElement();
  const std::vector<svg::SVGElement> selection = {root};

  EXPECT_TRUE(CollectRenderableGeometry(root).empty());
  EXPECT_TRUE(SnapshotSelectionWorldBounds(std::span<const svg::SVGElement>(selection)).empty());
}

TEST(SelectionAabbTest, SnapshotSelectionWorldBoundsMovesWithDrag) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kTwoRectSvg));

  SelectTool tool;

  tool.onMouseDown(app, Vector2d(40.0, 40.0), MouseModifiers{});
  ASSERT_TRUE(app.hasSelection());

  std::vector<Box2d> bounds =
      SnapshotSelectionWorldBounds(std::span<const svg::SVGElement>(app.selectedElements()));
  EXPECT_THAT(bounds, testing::ElementsAre(BoxFromXYWHIs(20.0, 20.0, 40.0, 40.0)));

  // INVARIANT: Composited drag previews leave the authored DOM bounds unchanged.
  tool.onMouseMove(app, Vector2d(70.0, 55.0), /*buttonHeld=*/true);
  ASSERT_TRUE(tool.activeDragPreview().has_value());

  bounds = SnapshotSelectionWorldBounds(std::span<const svg::SVGElement>(app.selectedElements()));
  EXPECT_THAT(bounds, testing::ElementsAre(BoxFromXYWHIs(20.0, 20.0, 40.0, 40.0)));
}

TEST(SelectionAabbTest, SnapshotUnionsGeometryDescendantsForGroupSelection) {
  constexpr std::string_view kGroupedSvg =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
              <defs>
                <filter id="blur"><feGaussianBlur stdDeviation="2"/></filter>
              </defs>
              <g id="grp" filter="url(#blur)">
                <rect id="child_a" x="20"  y="30"  width="40" height="40" fill="red"/>
                <rect id="child_b" x="140" y="150" width="20" height="30" fill="blue"/>
              </g>
            </svg>)svg";

  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kGroupedSvg));
  auto group = app.document().document().querySelector("#grp");
  ASSERT_TRUE(group.has_value());

  const std::vector<svg::SVGElement> selection = {*group};
  const std::vector<Box2d> bounds =
      SnapshotSelectionWorldBounds(std::span<const svg::SVGElement>(selection));

  EXPECT_THAT(bounds, testing::ElementsAre(BoxFromXYWHIs(20.0, 30.0, 140.0, 150.0)));
}

TEST(SelectionAabbTest, SnapshotSkipsNonRenderedContainerDescendants) {
  constexpr std::string_view kSvg =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
              <g id="grp">
                <defs>
                  <clipPath id="clip">
                    <rect id="hidden" x="5" y="5" width="5" height="5"/>
                  </clipPath>
                </defs>
                <rect id="visible" x="80" y="80" width="40" height="40" fill="green"/>
              </g>
            </svg>)svg";

  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kSvg));
  auto group = app.document().document().querySelector("#grp");
  ASSERT_TRUE(group.has_value());

  const std::vector<svg::SVGElement> selection = {*group};
  const std::vector<Box2d> bounds =
      SnapshotSelectionWorldBounds(std::span<const svg::SVGElement>(selection));

  EXPECT_THAT(bounds, testing::ElementsAre(BoxFromXYWHIs(80.0, 80.0, 40.0, 40.0)));
}

TEST(SelectionAabbTest, SnapshotSkipsGeometryWithoutWorldBounds) {
  constexpr std::string_view kSvg =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
              <g id="grp">
                <path id="empty" d=""/>
                <rect id="visible" x="80" y="80" width="40" height="40" fill="green"/>
              </g>
            </svg>)svg";

  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kSvg));
  auto group = app.document().document().querySelector("#grp");
  ASSERT_TRUE(group.has_value());

  const std::vector<svg::SVGElement> selection = {*group};
  const std::vector<Box2d> bounds =
      SnapshotSelectionWorldBounds(std::span<const svg::SVGElement>(selection));

  ASSERT_EQ(bounds.size(), 1u);
  EXPECT_EQ(bounds[0], Box2d::FromXYWH(80.0, 80.0, 40.0, 40.0));
}

TEST(SelectionAabbTest, CollectRenderableGeometrySkipsAllNonRenderedContainerTypes) {
  constexpr std::string_view kSvg =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
              <defs id="defs">
                <rect id="defs_rect" x="1" y="1" width="2" height="2"/>
              </defs>
              <clipPath id="clip"><rect id="clip_rect" x="2" y="2" width="2" height="2"/></clipPath>
              <mask id="mask"><rect id="mask_rect" x="3" y="3" width="2" height="2"/></mask>
              <filter id="filter"><feGaussianBlur stdDeviation="1"/></filter>
              <pattern id="pattern"><rect id="pattern_rect" x="4" y="4" width="2" height="2"/></pattern>
              <linearGradient id="linear"><stop offset="0"/></linearGradient>
              <radialGradient id="radial"><stop offset="1"/></radialGradient>
              <symbol id="symbol"><rect id="symbol_rect" x="5" y="5" width="2" height="2"/></symbol>
              <marker id="marker"><path id="marker_path" d="M0 0 L1 1"/></marker>
              <style id="style">rect { fill: red; }</style>
              <rect id="visible" x="80" y="80" width="40" height="40" fill="green"/>
            </svg>)svg";

  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kSvg));

  constexpr std::string_view kContainerIds[] = {
      "defs", "clip", "mask", "filter", "pattern", "linear", "radial", "symbol", "marker", "style",
  };
  for (std::string_view id : kContainerIds) {
    auto container = app.document().document().querySelector(std::string("#") + std::string(id));
    ASSERT_TRUE(container.has_value()) << id;
    EXPECT_TRUE(CollectRenderableGeometry(*container).empty()) << id;
  }

  const std::vector<svg::SVGGeometryElement> geometry =
      CollectRenderableGeometry(app.document().document().svgElement());
  ASSERT_EQ(geometry.size(), 1u);
  EXPECT_EQ(geometry.front().id(), "visible");
}

TEST(SelectionAabbTest, SnapshotUsesTightTransformedPathBounds) {
  constexpr std::string_view kTriangleSvg =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" viewBox="-20 0 120 120">
              <path id="triangle" d="M 0 0 L 100 0 L 0 10 Z" fill="red"/>
            </svg>)svg";

  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kTriangleSvg));
  auto triangle = app.document().document().querySelector("#triangle");
  ASSERT_TRUE(triangle.has_value());
  triangle->cast<svg::SVGGraphicsElement>().setTransform(
      Transform2d::Rotate(MathConstants<double>::kPi / 4.0));

  const std::vector<svg::SVGElement> selection = {*triangle};
  const std::vector<Box2d> bounds =
      SnapshotSelectionWorldBounds(std::span<const svg::SVGElement>(selection));

  const Transform2d documentFromElement =
      triangle->cast<svg::SVGGraphicsElement>().elementFromWorld();
  Box2d expected = Box2d::CreateEmpty(documentFromElement.transformPosition(Vector2d(0.0, 0.0)));
  expected.addPoint(documentFromElement.transformPosition(Vector2d(100.0, 0.0)));
  expected.addPoint(documentFromElement.transformPosition(Vector2d(0.0, 10.0)));

  ASSERT_THAT(bounds, testing::ElementsAre(BoxNear(expected, 1e-6)));

  const Box2d looseBounds =
      documentFromElement.transformBox(Box2d::FromXYWH(0.0, 0.0, 100.0, 10.0));
  EXPECT_LT(bounds[0].height(), looseBounds.height())
      << "settled selection bounds must be the tight transformed path, not the selected "
         "path's transformed local AABB";
}

TEST(SelectionAabbTest, SnapshotIncludesGeometryStrokeExtents) {
  constexpr std::string_view kSvg =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 120">
              <rect id="stroked" x="20" y="30" width="40" height="50"
                    fill="red" stroke="black" stroke-width="10" stroke-linejoin="round"/>
            </svg>)svg";

  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kSvg));
  auto stroked = app.document().document().querySelector("#stroked");
  ASSERT_TRUE(stroked.has_value());

  const std::vector<svg::SVGElement> selection = {*stroked};
  const std::vector<Box2d> bounds =
      SnapshotSelectionWorldBounds(std::span<const svg::SVGElement>(selection));

  EXPECT_THAT(bounds, testing::ElementsAre(BoxFromXYWHIs(15.0, 25.0, 50.0, 60.0)));
}

TEST(SelectionAabbTest, MiterSelectionBoundsIncludeTheTip) {
  EditorApp app;
  ASSERT_THAT(app.loadFromString(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="64" height="64">
      <path id="stroke" d="M20 36 L32 20 L44 36" fill="none" stroke="green"
            stroke-width="10" stroke-linejoin="miter" stroke-miterlimit="1.7"/>
    </svg>)svg"),
              testing::IsTrue());
  const auto element = app.document().document().querySelector("#stroke");
  ASSERT_THAT(element, testing::Ne(std::nullopt));
  const std::vector<svg::SVGElement> selection = {*element};
  const auto bounds = SnapshotSelectionWorldBounds(selection);
  EXPECT_THAT(bounds,
              testing::ElementsAre(BoxNear(Box2d::FromXYWH(16, 35.0 / 3.0, 32, 82.0 / 3.0), 1e-9)));
}

TEST(SelectionAabbTest, SnapshotBoundsNonScalingStrokeUnderAnisotropicScale) {
  constexpr std::string_view kSvg =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 120">
              <g transform="scale(2, 1)">
                <rect id="stroked" x="20" y="30" width="40" height="50"
                      fill="red" stroke="black" stroke-width="10" stroke-linejoin="round"
                      vector-effect="non-scaling-stroke"/>
              </g>
            </svg>)svg";

  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kSvg));
  auto stroked = app.document().document().querySelector("#stroked");
  ASSERT_TRUE(stroked.has_value());

  const std::vector<svg::SVGElement> selection = {*stroked};
  const std::vector<Box2d> bounds =
      SnapshotSelectionWorldBounds(std::span<const svg::SVGElement>(selection));

  // INVARIANT: The host-space stroke adds the same 5px to both axes under anisotropic scale.
  EXPECT_THAT(bounds, testing::ElementsAre(
                          BoxNear(Box2d(Vector2d(35.0, 25.0), Vector2d(125.0, 85.0)), 1e-6)));
}

// INVARIANT: The dot in pat.a must resolve literally to keep the pattern stroke in local space.
TEST(SelectionAabbTest, SnapshotBoundsPatternNonScalingStrokeUsesLocalExpansion) {
  constexpr std::string_view kSvg =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 120">
              <defs>
                <pattern id="pat.a" width="4" height="4" patternUnits="userSpaceOnUse">
                  <rect width="4" height="4" fill="black"/>
                </pattern>
              </defs>
              <g transform="scale(2, 1)">
                <rect id="stroked" x="20" y="30" width="40" height="50"
                      fill="red" stroke="url(#pat.a)" stroke-width="10" stroke-linejoin="round"
                      vector-effect="non-scaling-stroke"/>
              </g>
            </svg>)svg";

  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kSvg));
  auto stroked = app.document().document().querySelector("#stroked");
  ASSERT_TRUE(stroked.has_value());

  const std::vector<svg::SVGElement> selection = {*stroked};
  const std::vector<Box2d> bounds =
      SnapshotSelectionWorldBounds(std::span<const svg::SVGElement>(selection));

  const double localHalfStroke = 5.0 / std::sqrt(2.0);
  EXPECT_THAT(bounds, testing::ElementsAre(BoxNear(
                          Box2d(Vector2d(40.0 - 2.0 * localHalfStroke, 30.0 - localHalfStroke),
                                Vector2d(120.0 + 2.0 * localHalfStroke, 80.0 + localHalfStroke)),
                          1e-6)));
}

TEST(SelectionAabbTest, SnapshotOccludingWorldBoundsIncludesOnlyLaterPaintedGeometry) {
  constexpr std::string_view kSvg =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
              <rect id="behind" x="1" y="1" width="2" height="3" fill="black"/>
              <g id="selected">
                <rect id="selected_child" x="20" y="20" width="40" height="40" fill="red"/>
              </g>
              <rect id="front_a" x="70" y="80" width="10" height="20" fill="blue"/>
              <g id="front_group">
                <rect id="front_b" x="100" y="110" width="30" height="40" fill="green"/>
              </g>
            </svg>)svg";

  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kSvg));
  auto selected = app.document().document().querySelector("#selected");
  ASSERT_TRUE(selected.has_value());

  const std::vector<svg::SVGElement> selection = {*selected};
  const std::vector<Box2d> bounds =
      SnapshotSelectionOccludingWorldBounds(std::span<const svg::SVGElement>(selection));

  EXPECT_THAT(bounds, testing::ElementsAre(BoxFromXYWHIs(70.0, 80.0, 10.0, 20.0),
                                           BoxFromXYWHIs(100.0, 110.0, 30.0, 40.0)));
}

TEST(SelectionAabbTest, SnapshotOccludingWorldBoundsRejectsEmptyAndMultiSelection) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kTwoRectSvg));
  auto r1 = app.document().document().querySelector("#r1");
  auto r2 = app.document().document().querySelector("#r2");
  ASSERT_TRUE(r1.has_value());
  ASSERT_TRUE(r2.has_value());

  EXPECT_TRUE(SnapshotSelectionOccludingWorldBounds({}).empty());

  const std::vector<svg::SVGElement> multiSelection = {*r1, *r2};
  EXPECT_TRUE(
      SnapshotSelectionOccludingWorldBounds(std::span<const svg::SVGElement>(multiSelection))
          .empty());
}

TEST(SelectionAabbTest, SnapshotOccludingWorldBoundsRejectsSourcelessElements) {
  svg::SVGDocument document;
  const svg::SVGElement root = document.svgElement();
  const std::vector<svg::SVGElement> selection = {root};

  EXPECT_TRUE(
      SnapshotSelectionOccludingWorldBounds(std::span<const svg::SVGElement>(selection)).empty());
}

TEST(SelectionAabbTest, RefreshSelectionBoundsCachePromotesOnlyDisplayedVersionAndClearsEmpty) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kTwoRectSvg));
  auto rect = app.document().document().querySelector("#r1");
  ASSERT_TRUE(rect.has_value());

  SelectionBoundsCache cache;
  const std::vector<svg::SVGElement> selection = {*rect};
  RefreshSelectionBoundsCache(cache, std::span<const svg::SVGElement>(selection),
                              /*currentDocVersion=*/7, /*displayedDocVersion=*/6);

  ASSERT_EQ(cache.pendingBoundsDoc.size(), 1u);
  EXPECT_TRUE(cache.displayedBoundsDoc.empty());
  PromoteSelectionBoundsIfReady(cache, /*displayedDocVersion=*/6);
  EXPECT_TRUE(cache.displayedBoundsDoc.empty());

  PromoteSelectionBoundsIfReady(cache, /*displayedDocVersion=*/7);
  ASSERT_EQ(cache.displayedBoundsDoc.size(), 1u);
  EXPECT_TRUE(cache.pendingBoundsDoc.empty());
  EXPECT_EQ(cache.pendingVersion, 0u);

  RefreshSelectionBoundsCache(cache, {}, /*currentDocVersion=*/8, /*displayedDocVersion=*/8);
  EXPECT_TRUE(cache.lastSelection.empty());
  EXPECT_TRUE(cache.displayedBoundsDoc.empty());
  EXPECT_TRUE(cache.displayedOccludingBoundsDoc.empty());
}

TEST(SelectionAabbTest, SnapshotSelectionWorldBoundsIncludesTextInkBounds) {
  constexpr std::string_view kSvg =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
              <text id="t" x="50" y="80" font-size="20" font-family="sans-serif">Hello</text>
            </svg>)svg";

  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kSvg));
  auto text = app.document().document().querySelector("#t");
  ASSERT_TRUE(text.has_value());

  const std::vector<svg::SVGElement> selection = {*text};
  const std::vector<Box2d> bounds =
      SnapshotSelectionWorldBounds(std::span<const svg::SVGElement>(selection));

  // INVARIANT: Text bounds cover the glyphs above the baseline even without an authored box.
  ASSERT_EQ(bounds.size(), 1u);
  EXPECT_GT(bounds[0].size().x, 0.0);
  EXPECT_GT(bounds[0].size().y, 0.0);
  EXPECT_NEAR(bounds[0].topLeft.x, 50.0, 3.0);
  EXPECT_LT(bounds[0].topLeft.y, 80.0);
  EXPECT_GT(bounds[0].bottomRight.y, 60.0);
}

TEST(SelectionAabbTest, SnapshotSelectionWorldBoundsMapsTextThroughItsTransform) {
  constexpr std::string_view kSvg =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 400 400">
              <text id="plain" x="50" y="80" font-size="20" font-family="sans-serif">Hello</text>
              <text id="moved" x="50" y="80" font-size="20" font-family="sans-serif"
                    transform="translate(100 40)">Hello</text>
            </svg>)svg";

  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kSvg));
  auto plain = app.document().document().querySelector("#plain");
  auto moved = app.document().document().querySelector("#moved");
  ASSERT_TRUE(plain.has_value());
  ASSERT_TRUE(moved.has_value());

  const std::vector<svg::SVGElement> selection = {*plain, *moved};
  const std::vector<Box2d> bounds =
      SnapshotSelectionWorldBounds(std::span<const svg::SVGElement>(selection));

  ASSERT_EQ(bounds.size(), 2u);
  EXPECT_NEAR(bounds[1].topLeft.x, bounds[0].topLeft.x + 100.0, 1e-6);
  EXPECT_NEAR(bounds[1].topLeft.y, bounds[0].topLeft.y + 40.0, 1e-6);
}

TEST(SelectionAabbTest, SnapshotSelectionWorldBoundsIncludesTextInsideSelectedGroup) {
  constexpr std::string_view kSvg =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
              <g id="group">
                <rect x="20" y="20" width="40" height="40" fill="red"/>
                <text x="50" y="180" font-size="20" font-family="sans-serif">Hello</text>
              </g>
            </svg>)svg";

  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kSvg));
  auto group = app.document().document().querySelector("#group");
  ASSERT_TRUE(group.has_value());

  const std::vector<svg::SVGElement> selection = {*group};
  const std::vector<Box2d> bounds =
      SnapshotSelectionWorldBounds(std::span<const svg::SVGElement>(selection));

  ASSERT_EQ(bounds.size(), 1u);
  EXPECT_LE(bounds[0].topLeft.y, 20.0 + 1e-6);
  EXPECT_GT(bounds[0].bottomRight.y, 160.0);
}

TEST(SelectionAabbTest, SnapshotSelectionWorldBoundsUsesAuthoredBoxForBoxText) {
  constexpr std::string_view kSvg =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 400 400">
              <text id="t" x="50" y="80" font-size="20" font-family="sans-serif"
                    data-donner-text-box-width="200" data-donner-text-box-height="120">Hi</text>
            </svg>)svg";

  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kSvg));
  auto text = app.document().document().querySelector("#t");
  ASSERT_TRUE(text.has_value());

  const std::vector<svg::SVGElement> selection = {*text};
  const std::vector<Box2d> bounds =
      SnapshotSelectionWorldBounds(std::span<const svg::SVGElement>(selection));

  ASSERT_EQ(bounds.size(), 1u);
  EXPECT_NEAR(bounds[0].topLeft.x, 50.0, 1e-6);
  EXPECT_NEAR(bounds[0].topLeft.y, 60.0, 1e-6);
  EXPECT_NEAR(bounds[0].size().x, 200.0, 1e-6);
  EXPECT_NEAR(bounds[0].size().y, 120.0, 1e-6);
}

TEST(SelectionAabbTest, AuthoredBoxOriginIsIndependentFromTextBaseline) {
  constexpr std::string_view kSvg =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 400 400">
              <text id="t" x="50" y="80" font-size="20" font-family="sans-serif"
                    data-donner-text-box-x="40" data-donner-text-box-y="45"
                    data-donner-text-box-width="200" data-donner-text-box-height="120">Hi</text>
            </svg>)svg";

  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kSvg));
  auto text = app.document().document().querySelector("#t");
  ASSERT_TRUE(text.has_value());

  const std::optional<Box2d> frame = text->cast<svg::SVGTextElement>().withWriteAccess(
      [&text](svg::DocumentWriteAccess&, EntityHandle) {
        return TextWorldFrameBounds(text->cast<svg::SVGTextElement>());
      });

  ASSERT_TRUE(frame.has_value());
  EXPECT_EQ(*frame, Box2d::FromXYWH(40.0, 45.0, 200.0, 120.0));
}

TEST(SelectionAabbTest, TextWorldFrameBoundsMapsAuthoredBoxThroughTransform) {
  constexpr std::string_view kSvg =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 400 400">
              <text id="t" x="50" y="80" font-size="20" font-family="sans-serif"
                    data-donner-text-box-width="200" data-donner-text-box-height="120"
                    transform="translate(100 40)">Hi</text>
            </svg>)svg";

  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kSvg));
  auto text = app.document().document().querySelector("#t");
  ASSERT_TRUE(text.has_value());

  const std::optional<Box2d> frame = text->cast<svg::SVGTextElement>().withWriteAccess(
      [&text](svg::DocumentWriteAccess&, EntityHandle) {
        return TextWorldFrameBounds(text->cast<svg::SVGTextElement>());
      });

  ASSERT_TRUE(frame.has_value());
  EXPECT_NEAR(frame->topLeft.x, 150.0, 1e-6);
  EXPECT_NEAR(frame->topLeft.y, 100.0, 1e-6);
  EXPECT_NEAR(frame->size().x, 200.0, 1e-6);
  EXPECT_NEAR(frame->size().y, 120.0, 1e-6);
}

TEST(SelectionAabbTest, TextWorldFrameBoundsUsesFullObjectExtentForPointText) {
  constexpr std::string_view kSvg =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
              <text id="t" x="50" y="80" font-size="20" font-family="sans-serif">Hello</text>
            </svg>)svg";

  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kSvg));
  auto text = app.document().document().querySelector("#t");
  ASSERT_TRUE(text.has_value());

  const auto boundsOf = [&](auto&& fn) {
    return text->cast<svg::SVGTextElement>().withWriteAccess(
        [&text, &fn](svg::DocumentWriteAccess&, EntityHandle) {
          return fn(text->cast<svg::SVGTextElement>());
        });
  };
  const std::optional<Box2d> frame =
      boundsOf([](const svg::SVGTextElement& element) { return TextWorldFrameBounds(element); });
  const std::optional<Box2d> ink =
      boundsOf([](const svg::SVGTextElement& element) { return TextWorldInkBounds(element); });
  const std::optional<Box2d> object = boundsOf([](const svg::SVGTextElement& element) {
    return std::optional<Box2d>(
        element.elementFromWorld().transformBox(element.objectBoundingBox()));
  });

  ASSERT_TRUE(frame.has_value());
  ASSERT_TRUE(ink.has_value());
  ASSERT_TRUE(object.has_value());
  EXPECT_EQ(*frame, *object);
  EXPECT_NE(*frame, *ink);
}

TEST(SelectionAabbTest, SnapshotOccludingBoundsAllowConcurrentDom) {
  constexpr std::string_view kSvg =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">
              <rect id="selected" x="20" y="20" width="40" height="40" fill="red"/>
              <rect id="front" x="70" y="80" width="10" height="20" fill="blue"/>
            </svg>)svg";

  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kSvg));
  app.document().document().setThreadingMode(svg::ThreadingMode::ConcurrentDom);
  auto selected = app.document().document().querySelector("#selected");
  ASSERT_TRUE(selected.has_value());

  const std::vector<svg::SVGElement> selection = {*selected};
  const std::vector<Box2d> bounds =
      SnapshotSelectionOccludingWorldBounds(std::span<const svg::SVGElement>(selection));

  EXPECT_THAT(bounds, testing::ElementsAre(BoxFromXYWHIs(70.0, 80.0, 10.0, 20.0)));
}

TEST(SelectionAabbTest, ImageElementContributesSelectionAndPostTransformWorldBounds) {
  constexpr std::string_view kSvg = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 160 96">
      <defs>
        <filter id="blur"><feGaussianBlur stdDeviation="4"/></filter>
      </defs>
      <image id="img" x="20" y="24" width="48" height="48" filter="url(#blur)"
             href="data:image/gif;base64,R0lGODlhAQABAIABAP8AAP///yH5BAEAAAEALAAAAAABAAEAAAICTAEAOw=="/>
      <g id="grp">
        <image id="nested" x="10" y="15" width="30" height="20"
               href="data:image/gif;base64,R0lGODlhAQABAIABAP8AAP///yH5BAEAAAEALAAAAAABAAEAAAICTAEAOw=="/>
      </g>
    </svg>
  )svg";

  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kSvg));
  auto img = app.document().document().querySelector("#img");
  auto grp = app.document().document().querySelector("#grp");
  ASSERT_TRUE(img.has_value());
  ASSERT_TRUE(grp.has_value());

  const std::vector<svg::SVGElement> imgSelection = {*img};
  EXPECT_THAT(SnapshotSelectionWorldBounds(imgSelection),
              testing::ElementsAre(BoxFromXYWHIs(20.0, 24.0, 48.0, 48.0)));

  const std::vector<svg::SVGElement> grpSelection = {*grp};
  EXPECT_THAT(SnapshotSelectionWorldBounds(grpSelection),
              testing::ElementsAre(BoxFromXYWHIs(10.0, 15.0, 30.0, 20.0)));

  // INVARIANT: Selection bounds must pick up image transforms before the next render pass.
  img->cast<svg::SVGGraphicsElement>().setTransform(Transform2d::Translate(12.0, -4.0));
  EXPECT_THAT(SnapshotSelectionWorldBounds(imgSelection),
              testing::ElementsAre(BoxFromXYWHIs(32.0, 20.0, 48.0, 48.0)));
}

TEST(SelectionAabbTest, UnitBearingStrokeWidthContributesToSelectionBounds) {
  constexpr std::string_view kEmSvg = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 120 120">
      <rect id="rect" x="30" y="30" width="40" height="40" fill="none" stroke="black"
            font-size="10" stroke-width="2em"/>
      <text id="label" x="20" y="90" font-size="20" fill="none" stroke="black"
            stroke-width="1em">T</text>
    </svg>
  )svg";
  constexpr std::string_view kPxSvg = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 120 120">
      <rect id="rect" x="30" y="30" width="40" height="40" fill="none" stroke="black"
            font-size="10" stroke-width="20px"/>
      <text id="label" x="20" y="90" font-size="20" fill="none" stroke="black"
            stroke-width="20px">T</text>
    </svg>
  )svg";

  EditorApp emApp;
  EditorApp pxApp;
  ASSERT_TRUE(emApp.loadFromString(kEmSvg));
  ASSERT_TRUE(pxApp.loadFromString(kPxSvg));

  auto emRect = emApp.document().document().querySelector("#rect");
  auto pxRect = pxApp.document().document().querySelector("#rect");
  ASSERT_TRUE(emRect.has_value());
  ASSERT_TRUE(pxRect.has_value());
  const std::vector<svg::SVGElement> emRectSel = {*emRect};
  const std::vector<svg::SVGElement> pxRectSel = {*pxRect};
  EXPECT_THAT(SnapshotSelectionWorldBounds(emRectSel),
              testing::ElementsAre(BoxFromXYWHIs(20.0, 20.0, 60.0, 60.0)));
  EXPECT_THAT(SnapshotSelectionWorldBounds(emRectSel),
              testing::Eq(SnapshotSelectionWorldBounds(pxRectSel)));

  const Transform2d scale = Transform2d::Scale(1.5, 1.5);
  EXPECT_THAT(SnapshotSelectionWorldBoundsTransformed(emRectSel, scale),
              testing::Eq(SnapshotSelectionWorldBoundsTransformed(pxRectSel, scale)));

  auto emText = emApp.document().document().querySelector("#label");
  auto pxText = pxApp.document().document().querySelector("#label");
  ASSERT_TRUE(emText.has_value());
  ASSERT_TRUE(pxText.has_value());
  const std::vector<svg::SVGElement> emTextSel = {*emText};
  const std::vector<svg::SVGElement> pxTextSel = {*pxText};
  EXPECT_THAT(SnapshotSelectionWorldBounds(emTextSel),
              testing::Eq(SnapshotSelectionWorldBounds(pxTextSel)));
  EXPECT_THAT(SnapshotSelectionWorldBoundsTransformed(emTextSel, scale),
              testing::Eq(SnapshotSelectionWorldBoundsTransformed(pxTextSel, scale)));
}

}  // namespace
}  // namespace donner::editor
