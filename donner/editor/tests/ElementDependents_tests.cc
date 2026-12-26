#include "donner/editor/ElementDependents.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <string_view>
#include <vector>

#include "donner/base/ParseWarningSink.h"
#include "donner/svg/parser/SVGParser.h"

namespace donner::editor {
namespace {

svg::SVGDocument ParseSvg(std::string_view source) {
  ParseWarningSink sink;
  auto result = svg::parser::SVGParser::ParseSVG(source, sink);
  EXPECT_FALSE(result.hasError()) << result.error();
  return std::move(result).result();
}

/// Count the dependents of the elements matching each selector in @p selectors.
ElementDependents DependentsOf(std::string_view source, std::vector<std::string_view> selectors,
                               const DependentScanLimits& limits = {}) {
  svg::SVGDocument document = ParseSvg(source);
  std::vector<svg::SVGElement> removed;
  for (std::string_view selector : selectors) {
    const std::optional<svg::SVGElement> element = document.querySelector(selector);
    EXPECT_TRUE(element.has_value()) << "no element matching " << selector;
    if (element.has_value()) {
      removed.push_back(*element);
    }
  }
  return CountElementDependents(document, removed, limits);
}

ElementDependents Complete(std::size_t count) {
  return {.count = count, .complete = true};
}

TEST(ElementDependentsTest, UseTargetsCountEachReferencingElement) {
  constexpr std::string_view kSvg = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" xmlns:xlink="http://www.w3.org/1999/xlink">
      <rect id="a" width="10" height="10"/>
      <use href="#a"/>
      <use xlink:href=" #a "/>
      <use href="other.svg#a"/>
    </svg>)svg";
  EXPECT_EQ(DependentsOf(kSvg, {"#a"}), Complete(2u))
      << "both same-document uses count; a reference into another file does not";
}

TEST(ElementDependentsTest, PercentEncodedReferencesCount) {
  constexpr std::string_view kSvg = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg">
      <linearGradient id="a b"/>
      <rect fill="url(#a%20b)" width="10" height="10"/>
      <use href="#a%20b"/>
      <use href="#a%2520b"/>
    </svg>)svg";
  EXPECT_THAT(DependentsOf(kSvg, {"linearGradient"}), testing::Eq(Complete(2u)));
}

TEST(ElementDependentsTest, PropertiesThatNameAnotherFileDoNotCount) {
  constexpr std::string_view kSvg = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg">
      <linearGradient id="a"/>
      <rect fill="url(other.svg#a)" marker-start="url(other.svg#a)" width="10" height="10"/>
      <rect style="filter: url(other.svg#a); mask: url(other.svg#a)" width="10" height="10"/>
      <rect clip-path="url(other.svg#a)" width="10" height="10"/>
    </svg>)svg";
  EXPECT_THAT(DependentsOf(kSvg, {"linearGradient"}), testing::Eq(Complete(0u)));
}

TEST(ElementDependentsTest, AnimatedHrefValuesCount) {
  constexpr std::string_view kSvg = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg">
      <g id="b"/>
      <use>
        <animate attributeName="href" values="#a; #b "/>
        <animate attributeName="href" values="#b;#a;#b"/>
        <animate attributeName="xlink:href" from="#b"/>
        <animate attributeName="href" to="#%62"/>
        <animate attributeName="href" by="#b"/>
        <set attributeName="href" to="#b"/>
        <animate attributeName="fill" values="#b;#c" from="#b" to="#b" by="#b"/>
        <set attributeName="fill" to="#b"/>
        <animate attributeName="href" values="#a;other.svg#b"/>
      </use>
    </svg>)svg";
  EXPECT_THAT(DependentsOf(kSvg, {"#b"}), testing::Eq(Complete(6u)));
}

TEST(ElementDependentsTest, PaintAttributesAndStyleAttributeCount) {
  constexpr std::string_view kSvg = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg">
      <linearGradient id="g"><stop offset="0" stop-color="red"/></linearGradient>
      <rect fill="url(#g)" width="10" height="10"/>
      <circle style="stroke: url('#g'); fill: none" r="5"/>
      <rect fill="url(#other)" width="10" height="10"/>
    </svg>)svg";
  EXPECT_EQ(DependentsOf(kSvg, {"#g"}), Complete(2u));
}

TEST(ElementDependentsTest, ClipMaskMarkerAndFilterReferencesCount) {
  constexpr std::string_view kSvg = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg">
      <defs>
        <clipPath id="clip"><rect width="5" height="5"/></clipPath>
        <mask id="mask"><rect width="5" height="5" fill="white"/></mask>
        <marker id="marker"><circle r="1"/></marker>
        <filter id="blur"><feGaussianBlur stdDeviation="1"/></filter>
      </defs>
      <rect clip-path="url(#clip)" width="10" height="10"/>
      <rect mask="url(#mask)" width="10" height="10"/>
      <path marker-end="url(#marker)" d="M0 0 L10 10"/>
      <rect filter="url(#blur)" width="10" height="10"/>
    </svg>)svg";
  EXPECT_EQ(DependentsOf(kSvg, {"#clip"}), Complete(1u));
  EXPECT_EQ(DependentsOf(kSvg, {"#mask"}), Complete(1u));
  EXPECT_EQ(DependentsOf(kSvg, {"#marker"}), Complete(1u));
  EXPECT_EQ(DependentsOf(kSvg, {"#blur"}), Complete(1u));
}

TEST(ElementDependentsTest, StylesheetRuleReferencesCountThroughComputedStyle) {
  constexpr std::string_view kSvg = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg">
      <style>.painted { fill: url(#g) }</style>
      <linearGradient id="g"><stop offset="0" stop-color="red"/></linearGradient>
      <rect class="painted" width="10" height="10"/>
      <rect class="painted" x="20" width="10" height="10"/>
      <rect width="10" height="10"/>
    </svg>)svg";
  EXPECT_EQ(DependentsOf(kSvg, {"#g"}), Complete(2u));
}

TEST(ElementDependentsTest, InheritedPaintCountsOnlyWhereItIsSpecified) {
  constexpr std::string_view kSvg = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg">
      <linearGradient id="g"><stop offset="0" stop-color="red"/></linearGradient>
      <g fill="url(#g)">
        <rect width="10" height="10"/>
        <rect x="20" width="10" height="10"/>
      </g>
    </svg>)svg";
  EXPECT_EQ(DependentsOf(kSvg, {"#g"}), Complete(1u));
}

TEST(ElementDependentsTest, FeImageTextPathAndGradientTemplateHrefsCount) {
  constexpr std::string_view kSvg = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg">
      <defs>
        <rect id="source" width="10" height="10"/>
        <path id="arc" d="M0 10 Q50 0 100 10"/>
        <linearGradient id="base"><stop offset="0" stop-color="red"/></linearGradient>
        <filter id="blend"><feImage href="#source"/></filter>
        <linearGradient id="derived" href="#base"/>
      </defs>
      <text><textPath href="#arc">along</textPath></text>
    </svg>)svg";
  EXPECT_EQ(DependentsOf(kSvg, {"#source"}), Complete(1u)) << "the feImage";
  EXPECT_EQ(DependentsOf(kSvg, {"#arc"}), Complete(1u)) << "the textPath";
  EXPECT_EQ(DependentsOf(kSvg, {"#base"}), Complete(1u)) << "the gradient that templates it";
}

TEST(ElementDependentsTest, AnimationSyncbaseAndEventBaseIdsCount) {
  constexpr std::string_view kSvg = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg">
      <rect id="target" width="10" height="10"/>
      <rect width="10" height="10">
        <animate id="first" attributeName="x" to="5" dur="1s"/>
      </rect>
      <rect width="10" height="10">
        <animate attributeName="x" to="5" dur="1s" begin="first.end"/>
        <animate attributeName="y" to="5" dur="1s" begin="2s" end="target.click + 1s"/>
        <set attributeName="fill" to="red" begin="first.repeat(2); 3s"/>
        <animate attributeName="width" to="5" dur="1s" begin="4s"/>
      </rect>
    </svg>)svg";
  EXPECT_EQ(DependentsOf(kSvg, {"#first"}), Complete(2u))
      << "the begin syncbase and the repeat syncbase; a plain offset names nothing";
  EXPECT_EQ(DependentsOf(kSvg, {"#target"}), Complete(1u)) << "the event-base end";
}

TEST(ElementDependentsTest, AnElementWithSeveralReferencesCountsOnce) {
  constexpr std::string_view kSvg = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg">
      <linearGradient id="g"><stop offset="0" stop-color="red"/></linearGradient>
      <rect fill="url(#g)" stroke="url(#g)" width="10" height="10"/>
    </svg>)svg";
  EXPECT_EQ(DependentsOf(kSvg, {"#g"}), Complete(1u));
}

TEST(ElementDependentsTest, ReferencesInsideTheRemovedSubtreeDoNotCount) {
  constexpr std::string_view kSvg = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg">
      <g id="layer">
        <linearGradient id="g"><stop offset="0" stop-color="red"/></linearGradient>
        <rect fill="url(#g)" width="10" height="10"/>
      </g>
    </svg>)svg";
  EXPECT_EQ(DependentsOf(kSvg, {"#layer"}), Complete(0u));
}

TEST(ElementDependentsTest, IdsOfDescendantsOfARemovedGroupCount) {
  constexpr std::string_view kSvg = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg">
      <g id="layer"><rect id="shape" width="10" height="10"/></g>
      <use href="#shape"/>
      <use href="#layer"/>
    </svg>)svg";
  EXPECT_EQ(DependentsOf(kSvg, {"#layer"}), Complete(2u));
}

TEST(ElementDependentsTest, ElementsWithoutIdsHaveNoDependents) {
  constexpr std::string_view kSvg = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg">
      <rect class="a" width="10" height="10"/>
      <use href="#a"/>
    </svg>)svg";
  EXPECT_EQ(DependentsOf(kSvg, {"rect"}), Complete(0u));
}

TEST(ElementDependentsTest, ExceedingTheElementLimitReportsAnIncompleteCount) {
  constexpr std::string_view kSvg = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg">
      <rect id="a" width="10" height="10"/>
      <use href="#a"/>
      <use href="#a"/>
      <use href="#a"/>
    </svg>)svg";
  const ElementDependents dependents = DependentsOf(kSvg, {"#a"}, {.maxElements = 3});
  EXPECT_THAT(dependents, ::testing::Field("complete", &ElementDependents::complete, false));
  EXPECT_LT(dependents.count, 3u) << "an incomplete count is only a lower bound";
}

TEST(ElementDependentsTest, ExceedingTheAttributeByteLimitReportsAnIncompleteCount) {
  constexpr std::string_view kSvg = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg">
      <rect id="a" width="10" height="10"/>
      <use href="#a"/>
    </svg>)svg";
  // Only the two-byte href is parsed, so only it is charged.
  EXPECT_EQ(DependentsOf(kSvg, {"#a"}, {.maxAttributeBytes = 2}), Complete(1u));
  EXPECT_THAT(DependentsOf(kSvg, {"#a"}, {.maxAttributeBytes = 1}),
              ::testing::Field("complete", &ElementDependents::complete, false));
}

TEST(ElementDependentsTest, StylesheetPaintAndMarkerReferencesThatDifferFromTheParentCount) {
  // Short ids are stored inline in the computed reference, so this covers reading an element's
  // own reference and its parent's side by side without either one going stale.
  constexpr std::string_view kSvg = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg">
      <style>
        g { fill: url(#a); stroke: url(#c); marker-start: url(#e); marker-mid: url(#h);
            marker-end: url(#m) }
        #t { fill: url(#b); stroke: url(#d); marker-start: url(#f); marker-mid: url(#k);
             marker-end: url(#n) }
      </style>
      <linearGradient id="a"/><linearGradient id="b"/>
      <linearGradient id="c"/><linearGradient id="d"/>
      <marker id="e"/><marker id="f"/><marker id="h"/><marker id="k"/>
      <marker id="m"/><marker id="n"/>
      <g id="layer"><path id="t" d="M0 0 L10 10"/></g>
    </svg>)svg";
  for (const char* own : {"#b", "#d", "#f", "#k", "#n"}) {
    EXPECT_EQ(DependentsOf(kSvg, {own}), Complete(1u)) << own << ": the path's own reference";
  }
  for (const char* inherited : {"#a", "#c", "#e", "#h", "#m"}) {
    EXPECT_EQ(DependentsOf(kSvg, {inherited}), Complete(1u))
        << inherited << ": only the group, where it is set";
  }
}

TEST(ElementDependentsTest, CollectReferencedIdsReadsDefinedIdsInFull) {
  // The scan visits siblings last to first, so a two-element limit stops before the first two
  // children; their id is still read, but the reference and the selector ids are not.
  svg::SVGDocument document = ParseSvg(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg">
      <style>#selected { fill: red }</style>
      <use id="first" href="#dangling"/>
      <rect width="1" height="1"/><rect width="1" height="1"/>
    </svg>)svg");
  const ReferencedIds ids = CollectReferencedIds(document, {.maxElements = 2});
  EXPECT_FALSE(ids.complete);
  EXPECT_TRUE(ids.names("first")) << "defined ids are read in full";
  EXPECT_FALSE(ids.names("selected")) << "selector ids past the limit are not read";
  EXPECT_FALSE(ids.names("dangling")) << "references past the limit are not read";
}

TEST(ElementDependentsTest, CollectReferencedIdsChargesEachSelectorIdAsACssComponent) {
  svg::SVGDocument document = ParseSvg(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg">
      <style>#one, #two { fill: red } g > #three { fill: blue }</style>
    </svg>)svg");
  const ReferencedIds all = CollectReferencedIds(document);
  EXPECT_TRUE(all.complete);
  for (const char* id : {"one", "two", "three"}) {
    EXPECT_TRUE(all.names(id)) << id;
  }
  EXPECT_FALSE(all.names("four"));

  EXPECT_TRUE(CollectReferencedIds(document, {.maxCssComponents = 3}).complete);
  EXPECT_FALSE(CollectReferencedIds(document, {.maxCssComponents = 2}).complete)
      << "a stylesheet naming more ids than the limit ends the scan incomplete";
}

TEST(ElementDependentsTest, AttributesTheScanDoesNotParseAreNotChargedAsBytes) {
  // Path data and point lists never hold references, so large geometry does not use up the byte
  // limit; the attributes the scan does parse still do.
  std::string svg = R"svg(<svg xmlns="http://www.w3.org/2000/svg">
      <rect id="a" width="10" height="10"/><use href="#a"/><path d="M0 0)svg";
  for (int i = 0; i < 100; ++i) {
    svg += " L" + std::to_string(i) + " " + std::to_string(i);
  }
  svg += R"svg("/><polyline points="0,0 10,10 20,0 30,10 40,0"/></svg>)svg";
  ASSERT_GT(svg.size(), 512u);

  EXPECT_EQ(DependentsOf(svg, {"#a"}, {.maxAttributeBytes = 64}), Complete(1u));
  svg::SVGDocument document = ParseSvg(svg);
  const ReferencedIds ids = CollectReferencedIds(document, {.maxAttributeBytes = 64});
  EXPECT_TRUE(ids.complete);
  EXPECT_TRUE(ids.names("a"));

  EXPECT_THAT(DependentsOf(svg, {"#a"}, {.maxAttributeBytes = 1}),
              ::testing::Field("complete", &ElementDependents::complete, false))
      << "the href is still charged";
}

TEST(ElementDependentsTest, ExceedingTheCssComponentLimitReportsAnIncompleteCount) {
  constexpr std::string_view kSvg = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg">
      <linearGradient id="a"><stop offset="0" stop-color="red"/></linearGradient>
      <rect width="10" height="10" style="stroke-width: 2; fill: url(#a)"/>
    </svg>)svg";
  EXPECT_EQ(DependentsOf(kSvg, {"#a"}), Complete(1u));
  EXPECT_THAT(DependentsOf(kSvg, {"#a"}, {.maxCssComponents = 1}),
              ::testing::Field("complete", &ElementDependents::complete, false));
}

TEST(ElementDependentsTest, ComputedMaskImageLayersAreChargedToTheCssComponentLimit) {
  std::string layers;
  for (int i = 0; i < 8; ++i) {
    if (i > 0) {
      layers += ", ";
    }
    layers += (i == 7) ? "url(#m)" : "linear-gradient(white, transparent)";
  }
  std::string svg = R"svg(<svg xmlns="http://www.w3.org/2000/svg"><style>rect { mask-image: )svg" +
                    layers + R"svg(; }</style><mask id="m"><rect width="4" height="4"/></mask>)svg";
  for (int i = 0; i < 4; ++i) {
    svg += R"svg(<rect width="10" height="10"/>)svg";
  }
  svg += "</svg>";

  // All 4 rects reference `#m` through the shared stylesheet `mask-image` rule.
  EXPECT_EQ(DependentsOf(svg, {"#m"}), Complete(4u));
  // With 4 rects x 8 layers = 32 computed mask layers, a tight CSS-component budget stops early
  // and reports an incomplete scan without copying the mask-image vectors.
  EXPECT_THAT(DependentsOf(svg, {"#m"}, {.maxCssComponents = 12}),
              ::testing::Field("complete", &ElementDependents::complete, false));
}

}  // namespace
}  // namespace donner::editor
