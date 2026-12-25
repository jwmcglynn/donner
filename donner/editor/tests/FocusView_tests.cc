#include "donner/editor/FocusView.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <optional>
#include <ostream>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "donner/base/FileOffset.h"
#include "donner/base/xml/XMLNode.h"
#include "donner/editor/DocumentSyncController.h"
#include "donner/editor/EditorApp.h"
#include "donner/editor/TextEditor.h"
#include "donner/svg/DocumentState.h"
#include "donner/svg/SVGUnknownElement.h"
#include "donner/svg/parser/SVGParser.h"

namespace donner::editor {

void PrintTo(const LineRange& range, std::ostream* os) {
  *os << "LineRange{startLine=" << range.startLine << ", endLine=" << range.endLine << "}";
}

void PrintTo(const SourcePoint& point, std::ostream* os) {
  *os << "SourcePoint{line=" << point.line << ", column=" << point.column << "}";
}

void PrintTo(const FocusReferenceLink& link, std::ostream* os) {
  *os << "FocusReferenceLink{from=";
  PrintTo(link.from, os);
  *os << ", to=";
  PrintTo(link.to, os);
  *os << "}";
}

namespace {

using ::testing::AllOf;
using ::testing::ElementsAre;
using ::testing::Field;
using ::testing::IsEmpty;

auto LineRangeIs(int startLine, int endLine) {
  return AllOf(Field("startLine", &LineRange::startLine, startLine),
               Field("endLine", &LineRange::endLine, endLine));
}

auto SourcePointIs(const SourcePoint& expected) {
  return AllOf(Field("line", &SourcePoint::line, expected.line),
               Field("column", &SourcePoint::column, expected.column));
}

auto ReferenceLinkIs(const SourcePoint& from, const SourcePoint& to) {
  return AllOf(Field("from", &FocusReferenceLink::from, SourcePointIs(from)),
               Field("to", &FocusReferenceLink::to, SourcePointIs(to)));
}

constexpr std::string_view kNestedSvg =
    R"(<svg xmlns="http://www.w3.org/2000/svg">
  <g id="layer">
    <g id="inner">
      <rect id="target" x="1" y="2"/>
      <circle id="sibling"/>
    </g>
  </g>
</svg>)";

constexpr std::string_view kReferencedSvg =
    R"svg(<svg xmlns="http://www.w3.org/2000/svg">
  <defs>
    <linearGradient id="base">
      <stop offset="0" stop-color="red"/>
    </linearGradient>
    <linearGradient id="paint" href="#base">
      <stop offset="1" stop-color="blue"/>
    </linearGradient>
    <clipPath id="clip"><circle/></clipPath>
    <filter id="shadow"><feDropShadow/></filter>
  </defs>
  <g id="target" fill="url(#paint)" clip-path="url(#clip)" filter="url(#shadow)">
    <rect width="10" height="10"/>
  </g>
  <rect id="sibling"/>
</svg>)svg";

constexpr std::string_view kSubtreeReferencedSvg =
    R"svg(<svg xmlns="http://www.w3.org/2000/svg" xmlns:xlink="http://www.w3.org/1999/xlink">
  <defs>
    <path id="pathRef" d="M0 0H10"/>
    <marker id="arrow"><path d="M0 0L10 5L0 10Z"/></marker>
  </defs>
  <g id="target" style="marker-end: url(#arrow)">
    <use xlink:href="#pathRef"/>
  </g>
</svg>)svg";

constexpr std::string_view kCssReferencedSvg =
    R"svg(<svg xmlns="http://www.w3.org/2000/svg">
  <style>
    .cls-92 { fill: url(#paint); }
    #unused { stroke: red; }
  </style>
  <defs>
    <linearGradient id="paint"><stop offset="0" stop-color="red"/></linearGradient>
  </defs>
  <rect id="target" class="cls-92"/>
  <rect id="sibling"/>
</svg>)svg";

constexpr std::string_view kSelectorListSvg =
    R"svg(<svg xmlns="http://www.w3.org/2000/svg">
  <style>
    .hit, .miss { opacity: 0.5; }
  </style>
  <rect id="hit" class="hit"/>
  <rect id="miss" class="miss"/>
</svg>)svg";

constexpr std::string_view kStyleInDefsSvg =
    R"svg(<svg xmlns="http://www.w3.org/2000/svg">
  <defs>
    <style>
      .hit { fill: red; }
    </style>
  </defs>
  <rect id="hit" class="hit"/>
</svg>)svg";

constexpr std::string_view kStyleSourceMutationSvg =
    R"svg(<svg xmlns="http://www.w3.org/2000/svg">
  <style>
    .hit { fill: red; }
  </style>
  <g id="layer">
    <rect id="target" class="hit" x="0" y="0" width="10" height="10"/>
    <rect id="sibling" class="hit" x="20" y="0" width="10" height="10"/>
  </g>
</svg>)svg";

constexpr std::string_view kResourceReferrersSvg =
    R"svg(<svg xmlns="http://www.w3.org/2000/svg">
  <style>
    .from-css { fill: url(#paint); }
    .from-chain { stroke: url(#chained); }
  </style>
  <defs>
    <radialGradient id="paint"><stop offset="1" stop-color="red"/></radialGradient>
    <linearGradient id="chained" href="#paint"><stop offset="1"/></linearGradient>
  </defs>
  <rect id="cssTarget" class="from-css"/>
  <circle id="attrTarget" fill="url(#paint)"/>
  <path id="chainTarget" class="from-chain"/>
  <rect id="sibling"/>
</svg>)svg";

constexpr std::string_view kNestedSelectedReferencesSvg =
    R"svg(<svg xmlns="http://www.w3.org/2000/svg">
  <defs>
    <linearGradient id="paint"><stop offset="1"/></linearGradient>
  </defs>
  <g id="group" fill="url(#paint)">
    <rect id="child" fill="url(#paint)"/>
  </g>
</svg>)svg";

constexpr std::string_view kFilterFanoutSvg =
    R"svg(<svg xmlns="http://www.w3.org/2000/svg">
  <style>
    .uses-other { filter: url(#other); }
  </style>
  <defs>
    <filter id="glow"><feGaussianBlur/></filter>
    <filter id="other" href="#glow"><feOffset/></filter>
  </defs>
  <path id="letterD" filter="url(#glow)"/>
  <path id="otherUser" class="uses-other"/>
</svg>)svg";

constexpr std::string_view kDenseResourceReferrersSvg =
    R"svg(<svg xmlns="http://www.w3.org/2000/svg">
  <defs>
    <linearGradient id="paint"><stop offset="1"/></linearGradient>
  </defs>
  <rect id="r1" fill="url(#paint)"/>
  <rect id="r2" fill="url(#paint)"/>
  <rect id="r3" fill="url(#paint)"/>
  <rect id="r4" fill="url(#paint)"/>
  <rect id="r5" fill="url(#paint)"/>
  <rect id="r6" fill="url(#paint)"/>
</svg>)svg";

constexpr std::string_view kNonRenderedStopStyleSvg =
    R"svg(<svg xmlns="http://www.w3.org/2000/svg">
  <style>
    stop { stop-color: red; }
    .target { fill: url(#paint); }
  </style>
  <defs>
    <linearGradient id="paint">
      <stop id="paintStop" offset="0"/>
    </linearGradient>
  </defs>
  <rect id="target" class="target"/>
</svg>)svg";

constexpr std::string_view kUniversalStopStyleSvg =
    R"svg(<svg xmlns="http://www.w3.org/2000/svg">
  <style>
    * { stop-color: red; }
  </style>
  <defs>
    <linearGradient id="paint">
      <stop id="paintStop" offset="0"/>
    </linearGradient>
  </defs>
</svg>)svg";

constexpr std::string_view kDenseUniversalStyleSvg =
    R"svg(<svg xmlns="http://www.w3.org/2000/svg">
  <style>
    * { stroke-width: 0; }
  </style>
  <rect id="r1"/>
  <rect id="r2"/>
  <rect id="r3"/>
  <rect id="r4"/>
  <rect id="r5"/>
  <rect id="r6"/>
</svg>)svg";

constexpr std::string_view kGroupedCssChildrenSvg =
    R"svg(<svg xmlns="http://www.w3.org/2000/svg">
  <style>
    .glow { fill: white; }
    .bright { stroke: yellow; }
    .unused { opacity: 0.2; }
  </style>
  <g id="Lightning Glow Bright">
    <path id="boltA" class="glow"/>
    <path id="boltB" class="bright"/>
  </g>
  <path id="sibling" class="unused"/>
</svg>)svg";

constexpr std::string_view kGroupOwnAndChildCssSvg =
    R"svg(<svg xmlns="http://www.w3.org/2000/svg">
  <style>
    .outer { opacity: 0.8; }
    .inner { fill: white; }
  </style>
  <g id="group" class="outer">
    <path id="child" class="inner"/>
  </g>
</svg>)svg";

constexpr std::string_view kLooseReferenceSyntaxSvg =
    R"svg(<svg xmlns="http://www.w3.org/2000/svg">
  <style>
    .quoted { fill: url( "#paint" ); stroke: url( http://example.invalid/paint ); }
  </style>
  <defs>
    <linearGradient id="base"><stop offset="0"/></linearGradient>
    <linearGradient id="paint" href=" #base "><stop offset="1"/></linearGradient>
  </defs>
  <rect id="shape" width="10" height="10"/>
  <use id="target" href=" #shape " class="quoted"/>
  <use id="ignored" href=" not-a-fragment "/>
</svg>)svg";

constexpr std::string_view kAdditionalReferenceSyntaxSvg =
    R"svg(<svg xmlns="http://www.w3.org/2000/svg">
  <style>
    .target { fill: url('#paint'); stroke: url(#accent ); clip-path: url(#); }
  </style>
  <defs>
    <linearGradient id="paint"><stop offset="0"/></linearGradient>
    <clipPath id="accent"><circle/></clipPath>
  </defs>
  <rect id="target" class="target"/>
</svg>)svg";

constexpr std::string_view kWhitespaceAfterUrlQuoteSvg =
    R"svg(<svg xmlns="http://www.w3.org/2000/svg">
  <style>
    .target { fill: url( "  #paint" ); }
  </style>
  <defs>
    <linearGradient id="paint"><stop offset="0"/></linearGradient>
  </defs>
  <rect id="target" class="target"/>
</svg>)svg";

constexpr std::string_view kMissingReferenceSvg =
    R"svg(<svg xmlns="http://www.w3.org/2000/svg">
  <rect id="target" fill="url(#missing)"/>
  <rect id="sibling"/>
</svg>)svg";

constexpr std::string_view kUnknownStyleTargetSvg =
    R"svg(<svg xmlns="http://www.w3.org/2000/svg">
  <style>
    .decorated { fill: url(#paint); }
  </style>
  <defs>
    <linearGradient id="paint"><stop offset="0"/></linearGradient>
  </defs>
  <unknown id="custom" class="decorated"/>
  <rect id="visible"/>
</svg>)svg";

constexpr std::string_view kNoIdReferenceSvg =
    R"svg(<svg xmlns="http://www.w3.org/2000/svg">
  <defs>
    <linearGradient id="paint"><stop offset="0"/></linearGradient>
  </defs>
  <rect fill="url(#paint)"/>
</svg>)svg";

std::size_t OffsetForNeedle(std::string_view source, std::string_view needle) {
  const std::size_t offset = source.find(needle);
  EXPECT_NE(offset, std::string_view::npos) << needle;
  return offset;
}

SourcePoint PointForNeedle(std::string_view source, std::string_view needle) {
  const std::size_t offset = OffsetForNeedle(source, needle);

  int line = 0;
  std::size_t lineStart = 0;
  for (std::size_t i = 0; i < offset; ++i) {
    if (source[i] == '\n') {
      ++line;
      lineStart = i + 1;
    }
  }

  return SourcePoint{.line = line, .column = static_cast<int>(offset - lineStart)};
}

SourcePoint PointForAuthoredId(std::string_view source, std::string_view id) {
  SourcePoint point = PointForNeedle(source, std::string("id=\"") + std::string(id) + "\"");
  point.column += 4;
  return point;
}

SourcePoint PointForOpeningTagEnd(std::string_view source, std::string_view openingTagStart) {
  const std::size_t startOffset = OffsetForNeedle(source, openingTagStart);
  const std::size_t closeOffset = source.find('>', startOffset);
  EXPECT_NE(closeOffset, std::string_view::npos) << openingTagStart;
  const std::size_t offset = closeOffset == std::string_view::npos ? startOffset : closeOffset + 1;

  int line = 0;
  std::size_t lineStart = 0;
  for (std::size_t i = 0; i < offset; ++i) {
    if (source[i] == '\n') {
      ++line;
      lineStart = i + 1;
    }
  }

  return SourcePoint{.line = line, .column = static_cast<int>(offset - lineStart)};
}

SourcePoint PointForNeedleAfter(std::string_view source, std::string_view needle,
                                std::string_view after) {
  const std::size_t afterOffset = source.find(after);
  EXPECT_NE(afterOffset, std::string_view::npos) << after;
  const std::size_t offset = source.find(needle, afterOffset + after.size());
  EXPECT_NE(offset, std::string_view::npos) << needle;

  int line = 0;
  std::size_t lineStart = 0;
  for (std::size_t i = 0; i < offset; ++i) {
    if (source[i] == '\n') {
      ++line;
      lineStart = i + 1;
    }
  }

  return SourcePoint{.line = line, .column = static_cast<int>(offset - lineStart)};
}

bool ContainsLine(const std::vector<LineRange>& ranges, int line) {
  return std::ranges::any_of(ranges, [line](const LineRange& range) {
    return line >= range.startLine && line < range.endLine;
  });
}

bool ContainsElement(const std::vector<svg::SVGElement>& elements,
                     const std::optional<svg::SVGElement>& needle) {
  return needle.has_value() && std::ranges::find(elements, *needle) != elements.end();
}

std::vector<FocusReferenceLink> SortLinks(std::vector<FocusReferenceLink> links) {
  std::sort(links.begin(), links.end(),
            [](const FocusReferenceLink& a, const FocusReferenceLink& b) {
              if (a.from.line != b.from.line) {
                return a.from.line < b.from.line;
              }
              if (a.from.column != b.from.column) {
                return a.from.column < b.from.column;
              }
              if (a.to.line != b.to.line) {
                return a.to.line < b.to.line;
              }
              return a.to.column < b.to.column;
            });
  return links;
}

TEST(FocusViewTest, CssRopesUseExactWinningDeclarationAndFragmentId) {
  constexpr std::string_view source = R"SVG(<svg xmlns="http://www.w3.org/2000/svg">
<style>
  .group { --Ink: red; }
  #g { --Ink: #224466; }
  .art { stroke: var(--Ink); fill: url(#spectrum); }
</style>
<defs><linearGradient id="spectrum"><stop offset="0"/></linearGradient></defs>
<g class="group" id="g"><rect class="art" id="selection" width="16" height="16"/></g>
</svg>)SVG";
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(source));
  const auto target = app.document().document().querySelector("#selection");
  ASSERT_THAT(target, testing::Optional(testing::_));
  std::ignore = target->getComputedStyle();
  const auto partition = ComputeFocusPartition(app.document().document(), *target);
  EXPECT_THAT(partition.referenceLinks,
              testing::Contains(ReferenceLinkIs(PointForNeedleAfter(source, "--Ink", "var("),
                                                PointForNeedle(source, "--Ink: #224466"))));
  EXPECT_THAT(partition.referenceLinks,
              testing::Contains(ReferenceLinkIs(PointForNeedle(source, "#spectrum"),
                                                PointForNeedle(source, "spectrum\"><stop"))));
}

TEST(FocusViewTest, RepeatedVariableUsesConnectToTheWinnerForEachSelectedElement) {
  constexpr std::string_view source = R"SVG(<svg xmlns="http://www.w3.org/2000/svg">
<style>
.swatch { fill:var(--paint); stroke:var(--paint) }
.warm { --paint: coral }
.cool { --paint: indigo }
</style>
<rect class="swatch warm" id="first"/><circle class="swatch cool" id="second"/>
</svg>)SVG";
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(source));
  auto& document = app.document().document();
  const auto first = document.querySelector("#first");
  const auto second = document.querySelector("#second");
  ASSERT_THAT(first, testing::Optional(testing::_));
  ASSERT_THAT(second, testing::Optional(testing::_));
  std::ignore = first->getComputedStyle();
  std::ignore = second->getComputedStyle();
  const std::array selection{*first, *second};
  const auto partition = ComputeFocusPartition(document, selection);
  EXPECT_FALSE(partition.resourceLimitExceeded);
  for (const auto property : {"fill:var(", "stroke:var("}) {
    const auto use = PointForNeedleAfter(source, "--paint", property);
    EXPECT_THAT(partition.referenceLinks,
                testing::Contains(ReferenceLinkIs(use, PointForNeedle(source, "--paint: coral"))));
    EXPECT_THAT(partition.referenceLinks,
                testing::Contains(ReferenceLinkIs(use, PointForNeedle(source, "--paint: indigo"))));
  }
}

TEST(FocusViewTest, UrlUnderCaretResolvesWithoutAnyMatchingShape) {
  constexpr std::string_view source = R"SVG(<svg xmlns="http://www.w3.org/2000/svg">
<style>.unused { fill: var(--missing, var(--second, url(#spectrum))) }</style>
<defs><linearGradient id="spectrum"/></defs>
</svg>)SVG";
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(source));
  const auto focus = ComputeStyleFocusAtSourceOffset(app.document().document(),
                                                     OffsetForNeedle(source, "#spectrum") + 3);
  ASSERT_THAT(focus, testing::Optional(testing::_));
  EXPECT_THAT(focus->impactedElements, IsEmpty());
  EXPECT_THAT(focus->partition.referenceLinks,
              ElementsAre(ReferenceLinkIs(PointForNeedle(source, "#spectrum"),
                                          PointForAuthoredId(source, "spectrum"))));
}

TEST(FocusViewTest, ShowsSelectedElementAndAncestorTagsOnly) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kNestedSvg));
  std::optional<svg::SVGElement> target = app.document().document().querySelector("#target");
  ASSERT_TRUE(target.has_value());

  const FocusPartition partition = ComputeFocusPartition(app.document().document(), *target);

  EXPECT_THAT(partition.fullColor, ElementsAre(LineRangeIs(3, 4)));
  EXPECT_THAT(partition.dimmed, ElementsAre(LineRangeIs(0, 3), LineRangeIs(5, 8)));
  EXPECT_THAT(partition.hidden, ElementsAre(LineRangeIs(4, 5)));
}

TEST(FocusViewTest, EmptySelectionsAndNoSourceDocumentsReturnEmptyResults) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kNestedSvg));

  const std::vector<svg::SVGElement> emptySelection;
  EXPECT_TRUE(ComputeFocusPartition(app.document().document(), emptySelection).empty());
  EXPECT_EQ(
      ComputeReferenceHighlightSummary(app.document().document(), emptySelection).totalCount(), 0u);

  svg::SVGDocument document;
  svg::SVGSVGElement root = document.svgElement();
  svg::SVGElement child = svg::SVGUnknownElement::Create(document, "g");
  root.appendChild(child);

  EXPECT_TRUE(ComputeFocusPartition(document, child).empty());
  EXPECT_TRUE(ComputeFocusPartition(document, std::span<const svg::SVGElement>(&child, 1)).empty());
  EXPECT_FALSE(ComputeStyleFocusAtSourceOffset(document, 0).has_value());
  EXPECT_FALSE(ComputeStyleFocusPartitionAtSourceOffset(document, 0).has_value());
  EXPECT_EQ(ComputeReferenceHighlightSummary(document, std::span<const svg::SVGElement>(&child, 1))
                .totalCount(),
            0u);
}

TEST(FocusViewTest, StyleFocusRejectsOutOfRangeAndNonStyleOffsets) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kCssReferencedSvg));
  const std::string_view source = app.document().document().source();

  EXPECT_FALSE(
      ComputeStyleFocusAtSourceOffset(app.document().document(), source.size()).has_value());
  EXPECT_FALSE(ComputeStyleFocusPartitionAtSourceOffset(app.document().document(), source.size())
                   .has_value());
  EXPECT_FALSE(
      ComputeStyleFocusAtSourceOffset(app.document().document(),
                                      OffsetForNeedle(kCssReferencedSvg, R"(<rect id="sibling")"))
          .has_value());
}

TEST(FocusViewTest, IncludesReferencedPaintAndCompositingElements) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kReferencedSvg));
  std::optional<svg::SVGElement> target = app.document().document().querySelector("#target");
  ASSERT_TRUE(target.has_value());

  const FocusPartition partition = ComputeFocusPartition(app.document().document(), *target);

  EXPECT_THAT(partition.fullColor, ElementsAre(LineRangeIs(11, 14)));
  EXPECT_THAT(partition.referenceColor, ElementsAre(LineRangeIs(2, 10)));
  EXPECT_THAT(partition.dimmed,
              ElementsAre(LineRangeIs(0, 2), LineRangeIs(10, 11), LineRangeIs(15, 16)));
  EXPECT_THAT(partition.hidden, ElementsAre(LineRangeIs(14, 15)));
  EXPECT_THAT(SortLinks(partition.referenceLinks),
              ElementsAre(ReferenceLinkIs(PointForNeedle(kReferencedSvg, "#base"),
                                          PointForOpeningTagEnd(kReferencedSvg,
                                                                R"(<linearGradient id="base")")),
                          ReferenceLinkIs(PointForNeedle(kReferencedSvg, "#paint"),
                                          PointForAuthoredId(kReferencedSvg, "paint")),
                          ReferenceLinkIs(PointForNeedle(kReferencedSvg, "#clip"),
                                          PointForAuthoredId(kReferencedSvg, "clip")),
                          ReferenceLinkIs(PointForNeedle(kReferencedSvg, "#shadow"),
                                          PointForAuthoredId(kReferencedSvg, "shadow"))));
}

TEST(FocusViewTest, ParsesQuotedUrlReferencesAndWhitespaceTrimmedHref) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kLooseReferenceSyntaxSvg));
  std::optional<svg::SVGElement> target = app.document().document().querySelector("#target");
  ASSERT_TRUE(target.has_value());

  const FocusPartition partition = ComputeFocusPartition(app.document().document(), *target);

  EXPECT_TRUE(ContainsLine(partition.fullColor,
                           PointForNeedle(kLooseReferenceSyntaxSvg, R"(<use id="target")").line));
  EXPECT_TRUE(ContainsLine(partition.referenceColor,
                           PointForNeedle(kLooseReferenceSyntaxSvg, ".quoted").line));
  EXPECT_TRUE(
      ContainsLine(partition.referenceColor,
                   PointForNeedle(kLooseReferenceSyntaxSvg, R"(<linearGradient id="paint")").line));
  EXPECT_TRUE(
      ContainsLine(partition.referenceColor,
                   PointForNeedle(kLooseReferenceSyntaxSvg, R"(<linearGradient id="base")").line));
  EXPECT_TRUE(ContainsLine(partition.referenceColor,
                           PointForNeedle(kLooseReferenceSyntaxSvg, R"(<rect id="shape")").line));
  EXPECT_FALSE(ContainsLine(partition.fullColor,
                            PointForNeedle(kLooseReferenceSyntaxSvg, R"(<use id="ignored")").line));
  EXPECT_FALSE(ContainsLine(partition.referenceColor,
                            PointForNeedle(kLooseReferenceSyntaxSvg, R"(<use id="ignored")").line));

  EXPECT_THAT(
      partition.referenceLinks,
      testing::Contains(ReferenceLinkIs(PointForNeedle(kLooseReferenceSyntaxSvg, "#paint"),
                                        PointForAuthoredId(kLooseReferenceSyntaxSvg, "paint"))));
  EXPECT_THAT(
      partition.referenceLinks,
      testing::Contains(ReferenceLinkIs(
          PointForNeedle(kLooseReferenceSyntaxSvg, "#base"),
          PointForOpeningTagEnd(kLooseReferenceSyntaxSvg, R"(<linearGradient id="base")"))));
  EXPECT_THAT(partition.referenceLinks,
              testing::Contains(ReferenceLinkIs(
                  PointForNeedle(kLooseReferenceSyntaxSvg, "#shape"),
                  PointForNeedle(kLooseReferenceSyntaxSvg, R"(<rect id="shape")"))));
}

TEST(FocusViewTest, ReferenceSummaryHandlesLooseReferenceSyntax) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kLooseReferenceSyntaxSvg));
  std::optional<svg::SVGElement> target = app.document().document().querySelector("#target");
  std::optional<svg::SVGElement> ignored = app.document().document().querySelector("#ignored");
  ASSERT_TRUE(target.has_value());
  ASSERT_TRUE(ignored.has_value());

  const ReferenceHighlightSummary targetSummary = ComputeReferenceHighlightSummary(
      app.document().document(), std::span<const svg::SVGElement>(&*target, 1));
  EXPECT_TRUE(ContainsElement(targetSummary.referencedElements,
                              app.document().document().querySelector("#paint")));
  EXPECT_TRUE(ContainsElement(targetSummary.referencedElements,
                              app.document().document().querySelector("#shape")));
  EXPECT_TRUE(targetSummary.referencingElements.empty());

  const ReferenceHighlightSummary ignoredSummary = ComputeReferenceHighlightSummary(
      app.document().document(), std::span<const svg::SVGElement>(&*ignored, 1));
  EXPECT_EQ(ignoredSummary.totalCount(), 0u);
}

TEST(FocusViewTest, ParsesSingleQuotedAndUnquotedUrlReferenceBoundaries) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kAdditionalReferenceSyntaxSvg));
  std::optional<svg::SVGElement> target = app.document().document().querySelector("#target");
  ASSERT_TRUE(target.has_value());

  const FocusPartition partition = ComputeFocusPartition(app.document().document(), *target);

  EXPECT_TRUE(ContainsLine(
      partition.referenceColor,
      PointForNeedle(kAdditionalReferenceSyntaxSvg, R"(<linearGradient id="paint")").line));
  EXPECT_TRUE(
      ContainsLine(partition.referenceColor,
                   PointForNeedle(kAdditionalReferenceSyntaxSvg, R"(<clipPath id="accent")").line));
  EXPECT_THAT(partition.referenceLinks,
              testing::Contains(
                  ReferenceLinkIs(PointForNeedle(kAdditionalReferenceSyntaxSvg, "#paint"),
                                  PointForAuthoredId(kAdditionalReferenceSyntaxSvg, "paint"))));
  EXPECT_THAT(partition.referenceLinks,
              testing::Contains(
                  ReferenceLinkIs(PointForNeedle(kAdditionalReferenceSyntaxSvg, "#accent"),
                                  PointForAuthoredId(kAdditionalReferenceSyntaxSvg, "accent"))));
  EXPECT_GE(partition.referenceLinks.size(), 2u);
}

TEST(FocusViewTest, ParsesUrlReferenceWithWhitespaceAfterOpeningQuote) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kWhitespaceAfterUrlQuoteSvg));
  std::optional<svg::SVGElement> target = app.document().document().querySelector("#target");
  ASSERT_TRUE(target.has_value());

  const FocusPartition partition = ComputeFocusPartition(app.document().document(), *target);

  EXPECT_TRUE(ContainsLine(
      partition.referenceColor,
      PointForNeedle(kWhitespaceAfterUrlQuoteSvg, R"(<linearGradient id="paint")").line));
  EXPECT_THAT(
      partition.referenceLinks,
      testing::Contains(ReferenceLinkIs(PointForNeedle(kWhitespaceAfterUrlQuoteSvg, "#paint"),
                                        PointForAuthoredId(kWhitespaceAfterUrlQuoteSvg, "paint"))));
}

TEST(FocusViewTest, MissingReferencesDoNotCreateSourceLinksOrSummaryEntries) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kMissingReferenceSvg));
  std::optional<svg::SVGElement> target = app.document().document().querySelector("#target");
  ASSERT_TRUE(target.has_value());

  const FocusPartition partition = ComputeFocusPartition(app.document().document(), *target);

  EXPECT_TRUE(partition.referenceColor.empty());
  EXPECT_TRUE(partition.referenceLinks.empty());

  const ReferenceHighlightSummary summary = ComputeReferenceHighlightSummary(
      app.document().document(), std::span<const svg::SVGElement>(&*target, 1));
  EXPECT_EQ(summary.totalCount(), 0u);
}

TEST(FocusViewTest, StyleFocusIgnoresUnknownElementTargets) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kUnknownStyleTargetSvg));

  const std::optional<StyleFocus> focus = ComputeStyleFocusAtSourceOffset(
      app.document().document(), OffsetForNeedle(kUnknownStyleTargetSvg, ".decorated"));
  ASSERT_TRUE(focus.has_value());

  EXPECT_TRUE(focus->impactedElements.empty());
  EXPECT_FALSE(
      ContainsLine(focus->partition.referenceColor,
                   PointForNeedle(kUnknownStyleTargetSvg, R"(<unknown id="custom")").line));
  EXPECT_FALSE(
      ContainsLine(focus->partition.referenceColor,
                   PointForNeedle(kUnknownStyleTargetSvg, R"(<linearGradient id="paint")").line));
}

TEST(FocusViewTest, SourceLocationLossDropsFocusRatherThanGuessingRanges) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kReferencedSvg));
  std::optional<svg::SVGElement> target = app.document().document().querySelector("#target");
  std::optional<svg::SVGElement> paint = app.document().document().querySelector("#paint");
  ASSERT_TRUE(target.has_value());
  ASSERT_TRUE(paint.has_value());

  {
    std::optional<xml::XMLNode> paintNode = xml::XMLNode::TryCast(paint->entityHandle());
    ASSERT_TRUE(paintNode.has_value());
    paintNode->clearSourceLocation();
  }

  const FocusPartition partitionWithMissingReferenceRange =
      ComputeFocusPartition(app.document().document(), *target);
  EXPECT_THAT(
      partitionWithMissingReferenceRange.referenceLinks,
      testing::Not(testing::Contains(ReferenceLinkIs(
          PointForNeedle(kReferencedSvg, "#paint"), PointForAuthoredId(kReferencedSvg, "paint")))));
  EXPECT_FALSE(ContainsLine(partitionWithMissingReferenceRange.referenceColor,
                            PointForNeedle(kReferencedSvg, R"(<linearGradient id="paint")").line));

  {
    std::optional<xml::XMLNode> targetNode = xml::XMLNode::TryCast(target->entityHandle());
    ASSERT_TRUE(targetNode.has_value());
    targetNode->clearSourceLocation();
  }

  EXPECT_TRUE(ComputeFocusPartition(app.document().document(), *target).empty());
}

TEST(FocusViewTest, UrlUsesAuthoredIdWhenOpeningTagLocationIsMissing) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kReferencedSvg));
  std::optional<svg::SVGElement> target = app.document().document().querySelector("#target");
  std::optional<svg::SVGElement> paint = app.document().document().querySelector("#paint");
  ASSERT_TRUE(target.has_value());
  ASSERT_TRUE(paint.has_value());

  std::optional<xml::XMLNode> paintNode = xml::XMLNode::TryCast(paint->entityHandle());
  ASSERT_TRUE(paintNode.has_value());
  paintNode->clearOpeningTagLocation();

  const FocusPartition partition = ComputeFocusPartition(app.document().document(), *target);

  EXPECT_THAT(partition.referenceLinks,
              testing::Contains(ReferenceLinkIs(PointForNeedle(kReferencedSvg, "#paint"),
                                                PointForAuthoredId(kReferencedSvg, "paint"))));
}

TEST(FocusViewTest, MissingSelectedAncestorSourceRangeReturnsEmptyPartition) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kNestedSvg));
  std::optional<svg::SVGElement> target = app.document().document().querySelector("#target");
  std::optional<svg::SVGElement> inner = app.document().document().querySelector("#inner");
  ASSERT_TRUE(target.has_value());
  ASSERT_TRUE(inner.has_value());

  std::optional<xml::XMLNode> innerNode = xml::XMLNode::TryCast(inner->entityHandle());
  ASSERT_TRUE(innerNode.has_value());
  innerNode->clearSourceLocation();

  EXPECT_TRUE(ComputeFocusPartition(app.document().document(), *target).empty());
}

TEST(FocusViewTest, ReversedSelectedSourceRangeReturnsEmptyPartition) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kNestedSvg));
  std::optional<svg::SVGElement> target = app.document().document().querySelector("#target");
  ASSERT_TRUE(target.has_value());

  std::optional<xml::XMLNode> targetNode = xml::XMLNode::TryCast(target->entityHandle());
  ASSERT_TRUE(targetNode.has_value());
  targetNode->setSourceStartOffset(FileOffset::Offset(app.document().document().source().size()));
  targetNode->setSourceEndOffset(FileOffset::Offset(0));

  EXPECT_TRUE(ComputeFocusPartition(app.document().document(), *target).empty());
}

TEST(FocusViewTest, MalformedAncestorTagRangeUsesWholeRange) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kNestedSvg));
  std::optional<svg::SVGElement> target = app.document().document().querySelector("#target");
  std::optional<svg::SVGElement> inner = app.document().document().querySelector("#inner");
  ASSERT_TRUE(target.has_value());
  ASSERT_TRUE(inner.has_value());

  const std::size_t innerOffset = OffsetForNeedle(kNestedSvg, R"(<g id="inner")");
  std::optional<xml::XMLNode> innerNode = xml::XMLNode::TryCast(inner->entityHandle());
  ASSERT_TRUE(innerNode.has_value());
  innerNode->setSourceStartOffset(FileOffset::Offset(innerOffset));
  innerNode->setSourceEndOffset(FileOffset::Offset(innerOffset + 2));

  const FocusPartition partition = ComputeFocusPartition(app.document().document(), *target);

  EXPECT_FALSE(partition.empty());
  EXPECT_TRUE(ContainsLine(partition.dimmed, PointForNeedle(kNestedSvg, R"(<g id="inner")").line));
}

TEST(FocusViewTest, ReferenceHighlightSummaryCountsForwardReferences) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kReferencedSvg));
  std::optional<svg::SVGElement> target = app.document().document().querySelector("#target");
  ASSERT_TRUE(target.has_value());

  const ReferenceHighlightSummary summary = ComputeReferenceHighlightSummary(
      app.document().document(), std::span<const svg::SVGElement>(&*target, 1));

  EXPECT_EQ(summary.referencedElements.size(), 3u);
  EXPECT_TRUE(ContainsElement(summary.referencedElements,
                              app.document().document().querySelector("#paint")));
  EXPECT_TRUE(ContainsElement(summary.referencedElements,
                              app.document().document().querySelector("#clip")));
  EXPECT_TRUE(ContainsElement(summary.referencedElements,
                              app.document().document().querySelector("#shadow")));
  EXPECT_TRUE(summary.referencingElements.empty());
  EXPECT_EQ(summary.totalCount(), 3u);
}

TEST(FocusViewTest, ReferenceHighlightSummaryAllowsConcurrentDom) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kReferencedSvg));
  app.document().document().setThreadingMode(svg::ThreadingMode::ConcurrentDom);
  std::optional<svg::SVGElement> target = app.document().document().querySelector("#target");
  ASSERT_TRUE(target.has_value());

  const ReferenceHighlightSummary summary = ComputeReferenceHighlightSummary(
      app.document().document(), std::span<const svg::SVGElement>(&*target, 1));

  EXPECT_EQ(summary.referencedElements.size(), 3u);
  EXPECT_TRUE(summary.referencingElements.empty());
}

TEST(FocusViewTest, GroupSelectionDrawsOnlyOwnReferenceArrows) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kSubtreeReferencedSvg));
  std::optional<svg::SVGElement> target = app.document().document().querySelector("#target");
  ASSERT_TRUE(target.has_value());

  const FocusPartition partition = ComputeFocusPartition(app.document().document(), *target);

  EXPECT_THAT(partition.fullColor, ElementsAre(LineRangeIs(5, 8)));
  EXPECT_THAT(partition.referenceColor, ElementsAre(LineRangeIs(2, 4)));
  EXPECT_THAT(partition.hidden, IsEmpty());
  EXPECT_THAT(SortLinks(partition.referenceLinks),
              ElementsAre(ReferenceLinkIs(PointForNeedle(kSubtreeReferencedSvg, "#arrow"),
                                          PointForAuthoredId(kSubtreeReferencedSvg, "arrow"))));
}

TEST(FocusViewTest, IncludesMatchedCssRulesAndCssDeclarationReferences) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kCssReferencedSvg));
  std::optional<svg::SVGElement> target = app.document().document().querySelector("#target");
  ASSERT_TRUE(target.has_value());

  const FocusPartition partition = ComputeFocusPartition(app.document().document(), *target);

  EXPECT_TRUE(
      ContainsLine(partition.referenceColor, PointForNeedle(kCssReferencedSvg, ".cls-92").line));
  EXPECT_TRUE(ContainsLine(partition.dimmed, PointForNeedle(kCssReferencedSvg, "<style>").line));
  EXPECT_TRUE(ContainsLine(partition.dimmed, PointForNeedle(kCssReferencedSvg, "</style>").line));
  EXPECT_TRUE(
      ContainsLine(partition.referenceColor,
                   PointForNeedle(kCssReferencedSvg, R"(<linearGradient id="paint")").line));
  EXPECT_TRUE(ContainsLine(partition.fullColor,
                           PointForNeedle(kCssReferencedSvg, R"(<rect id="target")").line));
  EXPECT_FALSE(
      ContainsLine(partition.fullColor, PointForNeedle(kCssReferencedSvg, "#unused").line));
  EXPECT_FALSE(
      ContainsLine(partition.referenceColor, PointForNeedle(kCssReferencedSvg, "#unused").line));
  EXPECT_TRUE(ContainsLine(partition.hidden,
                           PointForNeedle(kCssReferencedSvg, R"(<rect id="sibling")").line));

  EXPECT_THAT(partition.referenceLinks,
              testing::Contains(
                  ReferenceLinkIs(PointForOpeningTagEnd(kCssReferencedSvg, R"(<rect id="target")"),
                                  PointForNeedle(kCssReferencedSvg, ".cls-92"))));
  EXPECT_THAT(partition.referenceLinks,
              testing::Contains(ReferenceLinkIs(PointForNeedle(kCssReferencedSvg, "#paint"),
                                                PointForAuthoredId(kCssReferencedSvg, "paint"))));
}

TEST(FocusViewTest, StyleOffsetFocusIncludesImpactedElementsAndCssDeclarationReferences) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kCssReferencedSvg));

  const std::optional<FocusPartition> partition = ComputeStyleFocusPartitionAtSourceOffset(
      app.document().document(), OffsetForNeedle(kCssReferencedSvg, ".cls-92"));
  ASSERT_TRUE(partition.has_value());

  EXPECT_TRUE(
      ContainsLine(partition->fullColor, PointForNeedle(kCssReferencedSvg, ".cls-92").line));
  EXPECT_TRUE(ContainsLine(partition->dimmed, PointForNeedle(kCssReferencedSvg, "<style>").line));
  EXPECT_TRUE(ContainsLine(partition->dimmed, PointForNeedle(kCssReferencedSvg, "</style>").line));
  EXPECT_FALSE(ContainsLine(partition->hidden, PointForNeedle(kCssReferencedSvg, "<style>").line));
  EXPECT_FALSE(ContainsLine(partition->hidden, PointForNeedle(kCssReferencedSvg, "</style>").line));
  EXPECT_TRUE(
      ContainsLine(partition->referenceColor,
                   PointForNeedle(kCssReferencedSvg, R"(<linearGradient id="paint")").line));
  EXPECT_TRUE(ContainsLine(partition->referenceColor,
                           PointForNeedle(kCssReferencedSvg, R"(<rect id="target")").line));
  EXPECT_TRUE(ContainsLine(partition->hidden,
                           PointForNeedle(kCssReferencedSvg, R"(<rect id="sibling")").line));

  EXPECT_THAT(partition->referenceLinks,
              testing::Contains(
                  ReferenceLinkIs(PointForOpeningTagEnd(kCssReferencedSvg, R"(<rect id="target")"),
                                  PointForNeedle(kCssReferencedSvg, ".cls-92"))));
  EXPECT_THAT(partition->referenceLinks,
              testing::Not(testing::Contains(
                  ReferenceLinkIs(PointForNeedle(kCssReferencedSvg, ".cls-92"),
                                  PointForNeedle(kCssReferencedSvg, R"(<rect id="target")")))));
  EXPECT_THAT(partition->referenceLinks,
              testing::Contains(ReferenceLinkIs(PointForNeedle(kCssReferencedSvg, "#paint"),
                                                PointForAuthoredId(kCssReferencedSvg, "paint"))));
}

TEST(FocusViewTest, StyleOffsetFocusUsesSelectorListBranchUnderCursor) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kSelectorListSvg));

  const std::optional<FocusPartition> hitPartition = ComputeStyleFocusPartitionAtSourceOffset(
      app.document().document(), OffsetForNeedle(kSelectorListSvg, ".hit"));
  ASSERT_TRUE(hitPartition.has_value());
  EXPECT_TRUE(ContainsLine(hitPartition->referenceColor,
                           PointForNeedle(kSelectorListSvg, R"(<rect id="hit")").line));
  EXPECT_TRUE(ContainsLine(hitPartition->hidden,
                           PointForNeedle(kSelectorListSvg, R"(<rect id="miss")").line));

  const std::optional<FocusPartition> blockPartition = ComputeStyleFocusPartitionAtSourceOffset(
      app.document().document(), OffsetForNeedle(kSelectorListSvg, "opacity"));
  ASSERT_TRUE(blockPartition.has_value());
  EXPECT_TRUE(ContainsLine(blockPartition->referenceColor,
                           PointForNeedle(kSelectorListSvg, R"(<rect id="hit")").line));
  EXPECT_TRUE(ContainsLine(blockPartition->referenceColor,
                           PointForNeedle(kSelectorListSvg, R"(<rect id="miss")").line));
}

TEST(FocusViewTest, StyleOffsetFocusShowsStyleElementAncestors) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kStyleInDefsSvg));

  const std::optional<FocusPartition> partition = ComputeStyleFocusPartitionAtSourceOffset(
      app.document().document(), OffsetForNeedle(kStyleInDefsSvg, ".hit"));
  ASSERT_TRUE(partition.has_value());

  EXPECT_TRUE(ContainsLine(partition->dimmed, PointForNeedle(kStyleInDefsSvg, "<svg").line));
  EXPECT_TRUE(ContainsLine(partition->dimmed, PointForNeedle(kStyleInDefsSvg, "<defs>").line));
  EXPECT_TRUE(ContainsLine(partition->dimmed, PointForNeedle(kStyleInDefsSvg, "<style>").line));
  EXPECT_TRUE(ContainsLine(partition->dimmed, PointForNeedle(kStyleInDefsSvg, "</style>").line));
  EXPECT_TRUE(ContainsLine(partition->dimmed, PointForNeedle(kStyleInDefsSvg, "</defs>").line));
  EXPECT_TRUE(ContainsLine(partition->dimmed, PointForNeedle(kStyleInDefsSvg, "</svg>").line));
  EXPECT_FALSE(ContainsLine(partition->hidden, PointForNeedle(kStyleInDefsSvg, "<defs>").line));
  EXPECT_FALSE(ContainsLine(partition->hidden, PointForNeedle(kStyleInDefsSvg, "</defs>").line));
}

TEST(FocusViewTest, StyleFocusReportsImpactedElementsForCanvasSelection) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kSelectorListSvg));

  const std::optional<StyleFocus> hitFocus = ComputeStyleFocusAtSourceOffset(
      app.document().document(), OffsetForNeedle(kSelectorListSvg, ".hit"));
  ASSERT_TRUE(hitFocus.has_value());
  ASSERT_EQ(hitFocus->impactedElements.size(), 1u);
  EXPECT_EQ(hitFocus->impactedElements[0].id(), "hit");

  const std::optional<StyleFocus> blockFocus = ComputeStyleFocusAtSourceOffset(
      app.document().document(), OffsetForNeedle(kSelectorListSvg, "opacity"));
  ASSERT_TRUE(blockFocus.has_value());
  ASSERT_EQ(blockFocus->impactedElements.size(), 2u);
  EXPECT_EQ(blockFocus->impactedElements[0].id(), "hit");
  EXPECT_EQ(blockFocus->impactedElements[1].id(), "miss");
}

TEST(FocusViewTest, StyleOffsetFocusSurvivesStructuredSourceTypingMutations) {
  struct MutationCase {
    std::string_view name;
    std::string_view oldText;
    std::string_view newText;
    bool expectParseError = false;
  };

  const MutationCase cases[] = {
      {
          .name = "replace styled element with same id and class",
          .oldText = R"(<rect id="target" class="hit" x="0" y="0" width="10" height="10"/>)",
          .newText = R"(<rect id="target" class="hit" x="2" y="3" width="12" height="14"/>)",
      },
      {
          .name = "remove styled element attribute",
          .oldText = R"( x="0")",
          .newText = "",
      },
      {
          .name = "delete styled sibling element",
          .oldText = R"(<rect id="sibling" class="hit" x="20" y="0" width="10" height="10"/>)",
          .newText = "",
      },
      {
          .name = "type malformed selected element attribute",
          .oldText = R"(width="10")",
          .newText = R"(width="10)",
          .expectParseError = true,
      },
  };

  for (const MutationCase& mutationCase : cases) {
    SCOPED_TRACE(mutationCase.name);

    EditorApp app;
    app.setStructuredEditingEnabled(true);
    ASSERT_TRUE(app.loadFromString(kStyleSourceMutationSvg));

    TextEditor textEditor;
    textEditor.setText(kStyleSourceMutationSvg);
    textEditor.resetTextChanged();
    DocumentSyncController controller{std::string(kStyleSourceMutationSvg)};

    std::optional<svg::SVGElement> selected = app.document().document().querySelector("#target");
    ASSERT_TRUE(selected.has_value());
    app.setSelection(*selected);

    const std::string currentText = textEditor.getText();
    const std::size_t editOffset = currentText.find(mutationCase.oldText);
    ASSERT_NE(editOffset, std::string::npos);

    textEditor.setSelection(
        textEditor.getCoordinatesAtByteOffset(editOffset),
        textEditor.getCoordinatesAtByteOffset(editOffset + mutationCase.oldText.size()));
    textEditor.insertText(mutationCase.newText);
    controller.handleTextEdits(app, textEditor, /*deltaSeconds=*/0.0f);

    const std::string editedSource = textEditor.getText();
    const std::optional<StyleFocus> focus = ComputeStyleFocusAtSourceOffset(
        app.document().document(), OffsetForNeedle(editedSource, ".hit"));
    if (!mutationCase.expectParseError) {
      ASSERT_TRUE(focus.has_value());
      EXPECT_FALSE(focus->impactedElements.empty());
    } else {
      EXPECT_TRUE(app.document().lastParseError().has_value());
    }
  }
}

TEST(FocusViewTest, SelectingGroupShowsDescendantCssRulesWithoutDescendantLinks) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kGroupedCssChildrenSvg));
  std::optional<svg::SVGElement> group =
      app.document().document().querySelector("#Lightning\\ Glow\\ Bright");
  ASSERT_TRUE(group.has_value());

  const FocusPartition partition = ComputeFocusPartition(app.document().document(), *group);

  EXPECT_TRUE(
      ContainsLine(partition.referenceColor, PointForNeedle(kGroupedCssChildrenSvg, ".glow").line));
  EXPECT_TRUE(ContainsLine(partition.referenceColor,
                           PointForNeedle(kGroupedCssChildrenSvg, ".bright").line));
  EXPECT_FALSE(
      ContainsLine(partition.fullColor, PointForNeedle(kGroupedCssChildrenSvg, ".unused").line));
  EXPECT_FALSE(ContainsLine(partition.referenceColor,
                            PointForNeedle(kGroupedCssChildrenSvg, ".unused").line));
  EXPECT_TRUE(ContainsLine(partition.hidden,
                           PointForNeedle(kGroupedCssChildrenSvg, R"(<path id="sibling")").line));

  EXPECT_THAT(partition.referenceLinks, IsEmpty());
}

TEST(FocusViewTest, SelectingGroupStillDrawsOwnCssRuleLink) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kGroupOwnAndChildCssSvg));
  std::optional<svg::SVGElement> group = app.document().document().querySelector("#group");
  ASSERT_TRUE(group.has_value());

  const FocusPartition partition = ComputeFocusPartition(app.document().document(), *group);

  EXPECT_TRUE(ContainsLine(partition.referenceColor,
                           PointForNeedle(kGroupOwnAndChildCssSvg, ".outer").line));
  EXPECT_TRUE(ContainsLine(partition.referenceColor,
                           PointForNeedle(kGroupOwnAndChildCssSvg, ".inner").line));
  EXPECT_THAT(SortLinks(partition.referenceLinks),
              ElementsAre(ReferenceLinkIs(
                  PointForOpeningTagEnd(kGroupOwnAndChildCssSvg, R"(<g id="group")"),
                  PointForNeedle(kGroupOwnAndChildCssSvg, ".outer"))));
}

TEST(FocusViewTest, SelectingMultipleElementsIncludesCssRuleLinksForEachSelection) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kGroupedCssChildrenSvg));
  std::optional<svg::SVGElement> boltA = app.document().document().querySelector("#boltA");
  std::optional<svg::SVGElement> boltB = app.document().document().querySelector("#boltB");
  ASSERT_TRUE(boltA.has_value());
  ASSERT_TRUE(boltB.has_value());

  const std::vector<svg::SVGElement> selection{*boltA, *boltB};
  const FocusPartition partition = ComputeFocusPartition(app.document().document(), selection);

  EXPECT_TRUE(ContainsLine(partition.fullColor,
                           PointForNeedle(kGroupedCssChildrenSvg, R"(<path id="boltA")").line));
  EXPECT_TRUE(ContainsLine(partition.fullColor,
                           PointForNeedle(kGroupedCssChildrenSvg, R"(<path id="boltB")").line));
  EXPECT_TRUE(
      ContainsLine(partition.referenceColor, PointForNeedle(kGroupedCssChildrenSvg, ".glow").line));
  EXPECT_TRUE(ContainsLine(partition.referenceColor,
                           PointForNeedle(kGroupedCssChildrenSvg, ".bright").line));
  EXPECT_THAT(partition.referenceLinks,
              testing::Contains(ReferenceLinkIs(
                  PointForOpeningTagEnd(kGroupedCssChildrenSvg, R"(<path id="boltA")"),
                  PointForNeedle(kGroupedCssChildrenSvg, ".glow"))));
  EXPECT_THAT(partition.referenceLinks,
              testing::Contains(ReferenceLinkIs(
                  PointForOpeningTagEnd(kGroupedCssChildrenSvg, R"(<path id="boltB")"),
                  PointForNeedle(kGroupedCssChildrenSvg, ".bright"))));
}

TEST(FocusViewTest, SelectingReferencedResourceIncludesReferringElementsAndCssRules) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kResourceReferrersSvg));
  std::optional<svg::SVGElement> paint = app.document().document().querySelector("#paint");
  ASSERT_TRUE(paint.has_value());

  const FocusPartition partition = ComputeFocusPartition(app.document().document(), *paint);

  EXPECT_TRUE(
      ContainsLine(partition.fullColor,
                   PointForNeedle(kResourceReferrersSvg, R"(<radialGradient id="paint")").line));
  EXPECT_TRUE(ContainsLine(partition.referenceColor,
                           PointForNeedle(kResourceReferrersSvg, ".from-css").line));
  EXPECT_TRUE(ContainsLine(partition.referenceColor,
                           PointForNeedle(kResourceReferrersSvg, ".from-chain").line));
  EXPECT_TRUE(
      ContainsLine(partition.referenceColor,
                   PointForNeedle(kResourceReferrersSvg, R"(<linearGradient id="chained")").line));
  EXPECT_TRUE(ContainsLine(partition.referenceColor,
                           PointForNeedle(kResourceReferrersSvg, R"(<rect id="cssTarget")").line));
  EXPECT_TRUE(
      ContainsLine(partition.referenceColor,
                   PointForNeedle(kResourceReferrersSvg, R"(<circle id="attrTarget")").line));
  EXPECT_TRUE(
      ContainsLine(partition.referenceColor,
                   PointForNeedle(kResourceReferrersSvg, R"(<path id="chainTarget")").line));
  EXPECT_TRUE(ContainsLine(partition.hidden,
                           PointForNeedle(kResourceReferrersSvg, R"(<rect id="sibling")").line));

  EXPECT_THAT(partition.referenceLinks, testing::Contains(ReferenceLinkIs(
                                            PointForNeedle(kResourceReferrersSvg, "#paint"),
                                            PointForAuthoredId(kResourceReferrersSvg, "paint"))));
  EXPECT_THAT(
      partition.referenceLinks,
      testing::Contains(ReferenceLinkIs(
          PointForNeedleAfter(kResourceReferrersSvg, "#paint", R"(<linearGradient id="chained")"),
          PointForOpeningTagEnd(kResourceReferrersSvg, R"(<radialGradient id="paint")"))));
  EXPECT_THAT(
      partition.referenceLinks,
      testing::Contains(ReferenceLinkIs(
          PointForNeedleAfter(kResourceReferrersSvg, "#paint", R"(<circle id="attrTarget")"),
          PointForAuthoredId(kResourceReferrersSvg, "paint"))));
  EXPECT_THAT(partition.referenceLinks, testing::Contains(ReferenceLinkIs(
                                            PointForNeedle(kResourceReferrersSvg, "#chained"),
                                            PointForAuthoredId(kResourceReferrersSvg, "chained"))));
}

TEST(FocusViewTest, ReferenceHighlightSummaryCountsReverseReferences) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kResourceReferrersSvg));
  std::optional<svg::SVGElement> paint = app.document().document().querySelector("#paint");
  ASSERT_TRUE(paint.has_value());

  const ReferenceHighlightSummary summary = ComputeReferenceHighlightSummary(
      app.document().document(), std::span<const svg::SVGElement>(&*paint, 1));

  EXPECT_TRUE(summary.referencedElements.empty());
  EXPECT_EQ(summary.referencingElements.size(), 3u);
  EXPECT_TRUE(ContainsElement(summary.referencingElements,
                              app.document().document().querySelector("#cssTarget")));
  EXPECT_TRUE(ContainsElement(summary.referencingElements,
                              app.document().document().querySelector("#attrTarget")));
  EXPECT_TRUE(ContainsElement(summary.referencingElements,
                              app.document().document().querySelector("#chained")));
  EXPECT_EQ(summary.totalCount(), 3u);
}

TEST(FocusViewTest, ReferenceSummaryForNoIdSelectionStillReportsForwardReferences) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kNoIdReferenceSvg));
  std::optional<svg::SVGElement> rect = app.document().document().querySelector("rect");
  ASSERT_TRUE(rect.has_value());

  const ReferenceHighlightSummary summary = ComputeReferenceHighlightSummary(
      app.document().document(), std::span<const svg::SVGElement>(&*rect, 1));

  EXPECT_TRUE(ContainsElement(summary.referencedElements,
                              app.document().document().querySelector("#paint")));
  EXPECT_TRUE(summary.referencingElements.empty());
  EXPECT_EQ(summary.totalCount(), 1u);
}

TEST(FocusViewTest, ReferenceHighlightSummaryHandlesNestedMultiSelectionOnce) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kNestedSelectedReferencesSvg));
  std::optional<svg::SVGElement> group = app.document().document().querySelector("#group");
  std::optional<svg::SVGElement> child = app.document().document().querySelector("#child");
  ASSERT_TRUE(group.has_value());
  ASSERT_TRUE(child.has_value());

  const std::vector<svg::SVGElement> selection{*group, *child};
  const ReferenceHighlightSummary summary =
      ComputeReferenceHighlightSummary(app.document().document(), selection);

  EXPECT_EQ(summary.referencedElements.size(), 1u);
  EXPECT_TRUE(ContainsElement(summary.referencedElements,
                              app.document().document().querySelector("#paint")));
  EXPECT_TRUE(summary.referencingElements.empty());
  EXPECT_EQ(summary.totalCount(), 1u);
}

TEST(FocusViewTest, ReferenceHighlightSummaryExcludesSelectedReverseReferences) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kResourceReferrersSvg));
  std::optional<svg::SVGElement> paint = app.document().document().querySelector("#paint");
  std::optional<svg::SVGElement> chained = app.document().document().querySelector("#chained");
  ASSERT_TRUE(paint.has_value());
  ASSERT_TRUE(chained.has_value());

  const std::vector<svg::SVGElement> selection{*paint, *chained};
  const ReferenceHighlightSummary summary =
      ComputeReferenceHighlightSummary(app.document().document(), selection);

  EXPECT_EQ(summary.referencingElements.size(), 3u);
  EXPECT_TRUE(ContainsElement(summary.referencingElements,
                              app.document().document().querySelector("#cssTarget")));
  EXPECT_TRUE(ContainsElement(summary.referencingElements,
                              app.document().document().querySelector("#attrTarget")));
  EXPECT_TRUE(ContainsElement(summary.referencingElements,
                              app.document().document().querySelector("#chainTarget")));
  EXPECT_FALSE(ContainsElement(summary.referencingElements, chained));
}

TEST(FocusViewTest, SuppressesReverseReferenceExpansionAfterFiveRefs) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kDenseResourceReferrersSvg));
  std::optional<svg::SVGElement> paint = app.document().document().querySelector("#paint");
  ASSERT_TRUE(paint.has_value());

  const FocusPartition partition = ComputeFocusPartition(app.document().document(), *paint);

  EXPECT_TRUE(ContainsLine(
      partition.fullColor,
      PointForNeedle(kDenseResourceReferrersSvg, R"(<linearGradient id="paint")").line));
  EXPECT_FALSE(ContainsLine(partition.referenceColor,
                            PointForNeedle(kDenseResourceReferrersSvg, R"(<rect id="r1")").line));
  EXPECT_FALSE(ContainsLine(partition.referenceColor,
                            PointForNeedle(kDenseResourceReferrersSvg, R"(<rect id="r6")").line));
  EXPECT_TRUE(ContainsLine(partition.hidden,
                           PointForNeedle(kDenseResourceReferrersSvg, R"(<rect id="r1")").line));
  EXPECT_THAT(partition.referenceLinks, IsEmpty());
}

TEST(FocusViewTest, StyleFocusSuppressesUniversalSelectorExpansionAfterFiveRefs) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kDenseUniversalStyleSvg));

  const std::optional<StyleFocus> focus = ComputeStyleFocusAtSourceOffset(
      app.document().document(), OffsetForNeedle(kDenseUniversalStyleSvg, "stroke-width"));
  ASSERT_TRUE(focus.has_value());

  EXPECT_TRUE(focus->reverseReferenceExpansionSuppressed);
  EXPECT_TRUE(focus->impactedElements.empty());
  EXPECT_TRUE(ContainsLine(focus->partition.fullColor,
                           PointForNeedle(kDenseUniversalStyleSvg, "* {").line));
  EXPECT_FALSE(ContainsLine(focus->partition.referenceColor,
                            PointForNeedle(kDenseUniversalStyleSvg, R"(<rect id="r1")").line));
  EXPECT_FALSE(ContainsLine(focus->partition.referenceColor,
                            PointForNeedle(kDenseUniversalStyleSvg, R"(<rect id="r6")").line));
  EXPECT_THAT(focus->partition.referenceLinks, IsEmpty());
}

TEST(FocusViewTest, ForwardFilterDependencyDoesNotReverseExpandOtherFilterReferrers) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kFilterFanoutSvg));
  std::optional<svg::SVGElement> letterD = app.document().document().querySelector("#letterD");
  ASSERT_TRUE(letterD.has_value());

  const FocusPartition partition = ComputeFocusPartition(app.document().document(), *letterD);

  EXPECT_TRUE(ContainsLine(partition.fullColor,
                           PointForNeedle(kFilterFanoutSvg, R"(<path id="letterD")").line));
  EXPECT_TRUE(ContainsLine(partition.referenceColor,
                           PointForNeedle(kFilterFanoutSvg, R"(<filter id="glow")").line));
  EXPECT_FALSE(ContainsLine(partition.fullColor,
                            PointForNeedle(kFilterFanoutSvg, R"(<filter id="other")").line));
  EXPECT_FALSE(ContainsLine(partition.referenceColor,
                            PointForNeedle(kFilterFanoutSvg, R"(<filter id="other")").line));
  EXPECT_FALSE(
      ContainsLine(partition.fullColor, PointForNeedle(kFilterFanoutSvg, ".uses-other").line));
  EXPECT_FALSE(
      ContainsLine(partition.referenceColor, PointForNeedle(kFilterFanoutSvg, ".uses-other").line));
  EXPECT_FALSE(ContainsLine(partition.fullColor,
                            PointForNeedle(kFilterFanoutSvg, R"(<path id="otherUser")").line));
  EXPECT_FALSE(ContainsLine(partition.referenceColor,
                            PointForNeedle(kFilterFanoutSvg, R"(<path id="otherUser")").line));

  EXPECT_THAT(partition.referenceLinks,
              testing::Contains(ReferenceLinkIs(
                  PointForNeedleAfter(kFilterFanoutSvg, "#glow", R"(<path id="letterD")"),
                  PointForAuthoredId(kFilterFanoutSvg, "glow"))));
}

TEST(FocusViewTest, SelectingFilterResourceStillIncludesTransitiveReferrers) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kFilterFanoutSvg));
  std::optional<svg::SVGElement> glow = app.document().document().querySelector("#glow");
  ASSERT_TRUE(glow.has_value());

  const FocusPartition partition = ComputeFocusPartition(app.document().document(), *glow);

  EXPECT_TRUE(ContainsLine(partition.fullColor,
                           PointForNeedle(kFilterFanoutSvg, R"(<filter id="glow")").line));
  EXPECT_TRUE(ContainsLine(partition.referenceColor,
                           PointForNeedle(kFilterFanoutSvg, R"(<filter id="other")").line));
  EXPECT_TRUE(
      ContainsLine(partition.referenceColor, PointForNeedle(kFilterFanoutSvg, ".uses-other").line));
  EXPECT_TRUE(ContainsLine(partition.referenceColor,
                           PointForNeedle(kFilterFanoutSvg, R"(<path id="otherUser")").line));

  EXPECT_THAT(partition.referenceLinks,
              testing::Contains(ReferenceLinkIs(
                  PointForNeedleAfter(kFilterFanoutSvg, "#glow", R"(<filter id="other")"),
                  PointForOpeningTagEnd(kFilterFanoutSvg, R"(<filter id="glow")"))));
  EXPECT_THAT(partition.referenceLinks,
              testing::Contains(ReferenceLinkIs(PointForNeedle(kFilterFanoutSvg, "#other"),
                                                PointForAuthoredId(kFilterFanoutSvg, "other"))));
}

TEST(FocusViewTest, ReferencedGradientOmitsCssRulesMatchedOnlyByStopDescendants) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kNonRenderedStopStyleSvg));
  std::optional<svg::SVGElement> target = app.document().document().querySelector("#target");
  ASSERT_TRUE(target.has_value());

  const FocusPartition partition = ComputeFocusPartition(app.document().document(), *target);

  EXPECT_TRUE(
      ContainsLine(partition.referenceColor,
                   PointForNeedle(kNonRenderedStopStyleSvg, R"(<linearGradient id="paint")").line));
  EXPECT_TRUE(ContainsLine(partition.referenceColor,
                           PointForNeedle(kNonRenderedStopStyleSvg, ".target").line));
  EXPECT_FALSE(
      ContainsLine(partition.fullColor, PointForNeedle(kNonRenderedStopStyleSvg, "stop {").line));
  EXPECT_FALSE(ContainsLine(partition.referenceColor,
                            PointForNeedle(kNonRenderedStopStyleSvg, "stop {").line));
}

TEST(FocusViewTest, SelectingStopOmitsUniversalSelectorProvenance) {
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(kUniversalStopStyleSvg));
  std::optional<svg::SVGElement> stop = app.document().document().querySelector("#paintStop");
  ASSERT_TRUE(stop.has_value());

  const FocusPartition partition = ComputeFocusPartition(app.document().document(), *stop);

  EXPECT_TRUE(ContainsLine(partition.fullColor,
                           PointForNeedle(kUniversalStopStyleSvg, R"(<stop id="paintStop")").line));
  EXPECT_FALSE(
      ContainsLine(partition.fullColor, PointForNeedle(kUniversalStopStyleSvg, "* {").line));
  EXPECT_FALSE(
      ContainsLine(partition.referenceColor, PointForNeedle(kUniversalStopStyleSvg, "* {").line));
}

TEST(FocusViewTest, ReturnsEmptyPartitionWithoutSourceLocations) {
  svg::SVGDocument document;
  svg::SVGSVGElement root = document.svgElement();
  svg::SVGElement child = svg::SVGUnknownElement::Create(document, "g");
  root.appendChild(child);

  EXPECT_TRUE(ComputeFocusPartition(document, child).empty());
}

TEST(FocusViewTest, BoundsLongForwardReferenceChains) {
  std::string source = "<svg xmlns='http://www.w3.org/2000/svg'><defs>";
  for (std::size_t i = 0; i < kMaximumFocusElements + 8u; ++i) {
    source += "<linearGradient id='g" + std::to_string(i) + "'";
    if (i + 1u < kMaximumFocusElements + 8u) {
      source += " href='#g" + std::to_string(i + 1u) + "'";
    }
    source += "/>";
  }
  source += "</defs><rect id='target' fill='url(#g0)'/></svg>";

  ParseWarningSink warnings = ParseWarningSink::Disabled();
  svg::parser::SVGParser::Options options;
  options.maximumTreeDepth = kMaximumFocusTraversalDepth + 8u;
  auto parsed = svg::parser::SVGParser::ParseSVG(source, warnings, options);
  ASSERT_FALSE(parsed.hasError());
  svg::SVGDocument document = std::move(parsed.result());
  const std::optional<svg::SVGElement> target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());

  const FocusPartition partition = ComputeFocusPartition(document, *target);
  EXPECT_FALSE(partition.empty());
  EXPECT_LE(partition.referenceLinks.size(), kMaximumFocusReferenceLinks);
  EXPECT_TRUE(partition.resourceLimitExceeded);
}

TEST(FocusViewTest, BoundsSharedTraversalAcrossWideReferenceChain) {
  std::string source = "<svg xmlns='http://www.w3.org/2000/svg'><defs>";
  constexpr std::size_t kGradientCount = 800u;
  for (std::size_t i = 0; i < kGradientCount; ++i) {
    source += "<linearGradient id='wide" + std::to_string(i) + "'";
    if (i + 1u < kGradientCount) {
      source += " href='#wide" + std::to_string(i + 1u) + "'";
    }
    source += "/>";
  }
  source += "</defs>";
  for (std::size_t i = 0; i < 7000u; ++i) {
    source += "<rect/>";
  }
  source += "</svg>";

  ParseWarningSink warnings = ParseWarningSink::Disabled();
  svg::parser::SVGParser::Options options;
  options.maximumTreeDepth = kMaximumFocusTraversalDepth + 8u;
  auto parsed = svg::parser::SVGParser::ParseSVG(source, warnings, options);
  ASSERT_FALSE(parsed.hasError());
  svg::SVGDocument document = std::move(parsed.result());
  std::vector<svg::SVGElement> selected;
  selected.reserve(kGradientCount);
  for (std::size_t i = 0; i < kGradientCount; ++i) {
    const std::optional<svg::SVGElement> gradient =
        document.querySelector("#wide" + std::to_string(i));
    ASSERT_TRUE(gradient.has_value());
    selected.push_back(*gradient);
  }

  const FocusPartition partition = ComputeFocusPartition(document, selected);
  EXPECT_TRUE(partition.resourceLimitExceeded);
  EXPECT_EQ(partition.traversalWork, kMaximumFocusTraversalWork);
}

TEST(FocusViewTest, BoundsDeepReferencedSubtreeTraversal) {
  std::string source = "<svg xmlns='http://www.w3.org/2000/svg'><defs><linearGradient id='deep'>";
  for (std::size_t depth = 0; depth <= kMaximumFocusTraversalDepth; ++depth) {
    source += "<g>";
  }
  source += "<stop offset='0'/>";
  for (std::size_t depth = 0; depth <= kMaximumFocusTraversalDepth; ++depth) {
    source += "</g>";
  }
  source += "</linearGradient></defs><rect id='target' fill='url(#deep)'/></svg>";

  ParseWarningSink warnings = ParseWarningSink::Disabled();
  svg::parser::SVGParser::Options options;
  options.maximumTreeDepth = kMaximumFocusTraversalDepth + 8u;
  auto parsed = svg::parser::SVGParser::ParseSVG(source, warnings, options);
  ASSERT_FALSE(parsed.hasError());
  svg::SVGDocument document = std::move(parsed.result());
  const std::optional<svg::SVGElement> target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());

  const FocusPartition partition = ComputeFocusPartition(document, *target);
  EXPECT_TRUE(partition.resourceLimitExceeded);
  EXPECT_GT(partition.traversalWork, 0u);
  EXPECT_LE(partition.traversalWork, kMaximumFocusTraversalWork);
}

TEST(FocusViewTest, BoundsLineIndexBeforeRetainingNewlineOffsets) {
  std::string source =
      "<svg xmlns='http://www.w3.org/2000/svg'><style>#target{fill:red}</style>"
      "<rect id='target'/>";
  source.append(kMaximumFocusLineStarts, '\n');
  source += "</svg>";

  ParseWarningSink warnings = ParseWarningSink::Disabled();
  auto parsed = svg::parser::SVGParser::ParseSVG(source, warnings);
  ASSERT_FALSE(parsed.hasError());
  svg::SVGDocument document = std::move(parsed.result());
  const std::optional<svg::SVGElement> target = document.querySelector("#target");
  ASSERT_TRUE(target.has_value());

  const FocusPartition elementFocus = ComputeFocusPartition(document, *target);
  EXPECT_TRUE(elementFocus.resourceLimitExceeded);
  EXPECT_LE(elementFocus.traversalWork, kMaximumFocusTraversalWork);

  const std::optional<StyleFocus> styleFocus =
      ComputeStyleFocusAtSourceOffset(document, source.find("#target"));
  ASSERT_TRUE(styleFocus.has_value());
  EXPECT_TRUE(styleFocus->partition.resourceLimitExceeded);
  EXPECT_LE(styleFocus->partition.traversalWork, kMaximumFocusTraversalWork);
}

TEST(FocusViewTest, ReportsFocusLineRangeTruncation) {
  constexpr std::size_t kSelectionCount = 512;
  std::string source = "<svg xmlns='http://www.w3.org/2000/svg'>";
  for (std::size_t i = 0; i < kSelectionCount; ++i) {
    source += "<g><g><g><g><g><rect id='selected" + std::to_string(i) + "'/></g></g></g></g></g>";
  }
  source += "</svg>";

  ParseWarningSink warnings = ParseWarningSink::Disabled();
  auto parsed = svg::parser::SVGParser::ParseSVG(source, warnings);
  ASSERT_FALSE(parsed.hasError());
  svg::SVGDocument document = std::move(parsed.result());
  std::vector<svg::SVGElement> selection;
  selection.reserve(kSelectionCount);
  for (std::size_t i = 0; i < kSelectionCount; ++i) {
    const std::optional<svg::SVGElement> element =
        document.querySelector("#selected" + std::to_string(i));
    ASSERT_TRUE(element.has_value());
    selection.push_back(*element);
  }

  const FocusPartition partition = ComputeFocusPartition(document, selection);
  EXPECT_TRUE(partition.resourceLimitExceeded);
  EXPECT_LE(partition.dimmed.size(), kMaximumFocusLineRanges);
}

TEST(FocusViewTest, BoundsSelectAllReferenceSummaryTraversal) {
  constexpr std::size_t kSelectionCount = 8191;
  std::string source = "<svg xmlns='http://www.w3.org/2000/svg'>";
  for (std::size_t i = 0; i < kSelectionCount; ++i) {
    source += "<g id='selected" + std::to_string(i) + "'/>";
  }
  source += "</svg>";

  EditorApp app;
  ASSERT_TRUE(app.loadFromString(source));
  std::vector<svg::SVGElement> selection;
  selection.reserve(kSelectionCount);
  for (std::optional<svg::SVGElement> child = app.document().document().svgElement().firstChild();
       child.has_value(); child = child->nextSibling()) {
    selection.push_back(*child);
  }
  ASSERT_EQ(selection.size(), kSelectionCount);

  const ReferenceHighlightSummary summary =
      ComputeReferenceHighlightSummary(app.document().document(), selection);
  EXPECT_TRUE(summary.resourceLimitExceeded);
  EXPECT_GT(summary.traversalWork, 0u);
  EXPECT_LE(summary.traversalWork, kMaximumFocusTraversalWork);
  EXPECT_LE(summary.totalCount(), kMaximumFocusElements);
}

std::vector<std::string> FocusElementIds(std::span<const svg::SVGElement> elements) {
  std::vector<std::string> ids;
  for (const svg::SVGElement& element : elements) {
    ids.emplace_back(std::string_view(element.id()));
  }
  return ids;
}

std::optional<svg::SVGDocument> ParseDeepFocusSvg(std::string_view source) {
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  svg::parser::SVGParser::Options options;
  options.maximumTreeDepth = kMaximumFocusTraversalDepth + 8u;
  auto parsed = svg::parser::SVGParser::ParseSVG(source, warnings, options);
  if (parsed.hasError()) {
    ADD_FAILURE() << parsed.error();
    return std::nullopt;
  }
  return std::move(parsed.result());
}

std::string DeepFocusGroupSvg() {
  std::string source = "<svg xmlns='http://www.w3.org/2000/svg'><g id='target'>";
  for (std::size_t depth = 0; depth <= kMaximumFocusTraversalDepth; ++depth) {
    source += "<g>";
  }
  source += "<rect width='10' height='10'/>";
  for (std::size_t depth = 0; depth <= kMaximumFocusTraversalDepth; ++depth) {
    source += "</g>";
  }
  source += "</g></svg>";
  return source;
}

TEST(FocusViewTest, CrLfSourceKeepsHalfOpenRangesAndExactReferenceCoordinates) {
  constexpr std::string_view source =
      "<svg xmlns=\"http://www.w3.org/2000/svg\">\r\n"
      "  <path id=\"shape\" d=\"M0 0H1\"/>\r\n"
      "  <use id=\"target\"\r\n"
      "       href=\"#shape\"/>\r\n"
      "</svg>\r\n";
  EditorApp app;
  ASSERT_THAT(app.loadFromString(source), testing::IsTrue());
  const auto target = app.document().document().querySelector("#target");
  ASSERT_THAT(target, testing::Optional(testing::_));
  const FocusPartition partition = ComputeFocusPartition(app.document().document(), *target);
  EXPECT_THAT(partition.fullColor, ElementsAre(LineRangeIs(2, 4)));
  EXPECT_THAT(partition.referenceColor, ElementsAre(LineRangeIs(1, 2)));
  EXPECT_THAT(partition.dimmed, ElementsAre(LineRangeIs(0, 1), LineRangeIs(4, 5)));
  EXPECT_THAT(partition.hidden, ElementsAre(LineRangeIs(5, 6)));
  EXPECT_THAT(partition.referenceLinks,
              ElementsAre(ReferenceLinkIs(SourcePoint{3, 13}, SourcePoint{1, 2})));
  EXPECT_THAT(partition.resourceLimitExceeded, testing::IsFalse());
  EXPECT_THAT(app.document().document().source(), testing::Eq(source));
  EXPECT_THAT(app.undoTimeline().entryCount(), testing::Eq(0u));
}

TEST(FocusViewTest, DuplicateSelectionsAndRepeatedReferencesKeepDistinctSummaryMembership) {
  constexpr std::string_view source =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg">
  <defs><linearGradient id="paint"><stop offset="0"/></linearGradient></defs>
  <rect id="target" fill="url(#paint)" stroke="url(#paint)"/>
</svg>)svg";
  EditorApp app;
  ASSERT_THAT(app.loadFromString(source), testing::IsTrue());
  const auto target = app.document().document().querySelector("#target");
  ASSERT_THAT(target, testing::Optional(testing::_));
  const std::vector<svg::SVGElement> selection{*target, *target, *target};
  const ReferenceHighlightSummary summary =
      ComputeReferenceHighlightSummary(app.document().document(), selection);
  EXPECT_THAT(FocusElementIds(summary.referencedElements), ElementsAre("paint"));
  EXPECT_THAT(summary.referencingElements, IsEmpty());
  EXPECT_THAT(summary.totalCount(), testing::Eq(1u));
  EXPECT_THAT(summary.resourceLimitExceeded, testing::IsFalse());
  const FocusPartition once = ComputeFocusPartition(app.document().document(), *target);
  const FocusPartition repeated = ComputeFocusPartition(app.document().document(), selection);
  EXPECT_THAT(repeated.fullColor, testing::ElementsAreArray(once.fullColor));
  EXPECT_THAT(repeated.referenceColor, testing::ElementsAreArray(once.referenceColor));
  EXPECT_THAT(repeated.dimmed, testing::ElementsAreArray(once.dimmed));
  EXPECT_THAT(repeated.hidden, testing::ElementsAreArray(once.hidden));
  EXPECT_THAT(repeated.referenceLinks, testing::UnorderedElementsAreArray(once.referenceLinks));
  EXPECT_THAT(repeated.resourceLimitExceeded, testing::IsFalse());
}

TEST(FocusViewTest, CyclicResourceContextTerminatesWhileSummaryRemainsDirect) {
  constexpr std::string_view source =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg">
  <defs>
    <linearGradient id="first" href="#second"/>
    <linearGradient id="second" href="#first"/>
  </defs>
  <rect id="target" fill="url(#first)"/>
</svg>)svg";
  EditorApp app;
  ASSERT_THAT(app.loadFromString(source), testing::IsTrue());
  const auto target = app.document().document().querySelector("#target");
  ASSERT_THAT(target, testing::Optional(testing::_));
  const FocusPartition partition = ComputeFocusPartition(app.document().document(), *target);
  EXPECT_THAT(partition.fullColor, ElementsAre(LineRangeIs(5, 6)));
  EXPECT_THAT(partition.referenceColor, ElementsAre(LineRangeIs(2, 4)));
  EXPECT_THAT(partition.referenceLinks,
              testing::UnorderedElementsAre(
                  ReferenceLinkIs(PointForNeedle(source, "#second"),
                                  PointForOpeningTagEnd(source, R"(<linearGradient id="second")")),
                  ReferenceLinkIs(PointForNeedle(source, "#first"),
                                  PointForOpeningTagEnd(source, R"(<linearGradient id="first")")),
                  ReferenceLinkIs(PointForNeedleAfter(source, "#first", R"(<rect id="target")"),
                                  PointForAuthoredId(source, "first"))));
  const std::vector<svg::SVGElement> selection{*target};
  const ReferenceHighlightSummary summary =
      ComputeReferenceHighlightSummary(app.document().document(), selection);
  EXPECT_THAT(FocusElementIds(summary.referencedElements), ElementsAre("first"));
  EXPECT_THAT(summary.referencingElements, IsEmpty());
  EXPECT_THAT(partition.resourceLimitExceeded, testing::IsFalse());
  EXPECT_THAT(summary.resourceLimitExceeded, testing::IsFalse());
}

TEST(FocusViewTest, DeclarationFocusMatchesTheWholeSelectorListAndWrapperPreservesItsPartition) {
  EditorApp app;
  ASSERT_THAT(app.loadFromString(kSelectorListSvg), testing::IsTrue());
  const std::size_t offset = OffsetForNeedle(kSelectorListSvg, "opacity");
  const auto focus = ComputeStyleFocusAtSourceOffset(app.document().document(), offset);
  ASSERT_THAT(focus, testing::Optional(testing::_));
  EXPECT_THAT(FocusElementIds(focus->impactedElements),
              testing::UnorderedElementsAre("hit", "miss"));
  EXPECT_THAT(focus->reverseReferenceExpansionSuppressed, testing::IsFalse());
  EXPECT_THAT(focus->partition.fullColor, ElementsAre(LineRangeIs(2, 3)));
  const auto partition =
      ComputeStyleFocusPartitionAtSourceOffset(app.document().document(), offset);
  ASSERT_THAT(partition, testing::Optional(testing::_));
  EXPECT_THAT(partition->fullColor, testing::ElementsAreArray(focus->partition.fullColor));
  EXPECT_THAT(partition->referenceColor,
              testing::ElementsAreArray(focus->partition.referenceColor));
  EXPECT_THAT(partition->dimmed, testing::ElementsAreArray(focus->partition.dimmed));
  EXPECT_THAT(partition->hidden, testing::ElementsAreArray(focus->partition.hidden));
  EXPECT_THAT(partition->referenceLinks,
              testing::UnorderedElementsAreArray(focus->partition.referenceLinks));
  EXPECT_THAT(partition->resourceLimitExceeded, testing::IsFalse());
  EXPECT_THAT(app.document().document().source(), testing::Eq(kSelectorListSvg));
}

TEST(FocusViewTest, UnmatchedRuleFocusKeepsOnlyItsRuleAndAncestorContext) {
  constexpr std::string_view source =
      R"(<svg xmlns="http://www.w3.org/2000/svg">
  <style>
    .unmatched { opacity: 0.5; }
  </style>
  <rect id="other"/>
</svg>)";
  EditorApp app;
  ASSERT_THAT(app.loadFromString(source), testing::IsTrue());
  const auto focus = ComputeStyleFocusAtSourceOffset(app.document().document(),
                                                     OffsetForNeedle(source, "opacity"));
  ASSERT_THAT(focus, testing::Optional(testing::_));
  EXPECT_THAT(focus->impactedElements, IsEmpty());
  EXPECT_THAT(focus->reverseReferenceExpansionSuppressed, testing::IsFalse());
  EXPECT_THAT(focus->partition.fullColor, ElementsAre(LineRangeIs(2, 3)));
  EXPECT_THAT(focus->partition.referenceColor, IsEmpty());
  EXPECT_THAT(focus->partition.dimmed,
              ElementsAre(LineRangeIs(0, 2), LineRangeIs(3, 4), LineRangeIs(5, 6)));
  EXPECT_THAT(focus->partition.hidden, ElementsAre(LineRangeIs(4, 5)));
  EXPECT_THAT(focus->partition.referenceLinks, IsEmpty());
}

TEST(FocusViewTest, StyleFocusIdentifiesEachRenderedSvgElementKind) {
  for (const std::string_view shape : {
           R"(<circle id="target" class="hit" r="3"/>)",
           R"(<ellipse id="target" class="hit" rx="3" ry="2"/>)",
           R"(<g id="target" class="hit"><rect width="2" height="2"/></g>)",
           R"(<image id="target" class="hit" width="2" height="2"/>)",
           R"(<line id="target" class="hit" x2="3"/>)",
           R"(<path id="target" class="hit" d="M0 0H3"/>)",
           R"(<polygon id="target" class="hit" points="0,0 3,0 3,3"/>)",
           R"(<polyline id="target" class="hit" points="0,0 3,0 3,3"/>)",
           R"(<rect id="target" class="hit" width="2" height="2"/>)",
           R"(<svg id="target" class="hit" width="3" height="3"><rect/></svg>)",
           R"(<text id="target" class="hit">Hello</text>)",
           R"(<text><textPath id="target" class="hit" href="#curve">Hello</textPath></text>)",
           R"(<text><tspan id="target" class="hit">Hello</tspan></text>)",
           R"(<use id="target" class="hit" href="#curve"/>)",
       }) {
    SCOPED_TRACE(shape);
    std::string source =
        R"(<svg xmlns="http://www.w3.org/2000/svg"><style>.hit { opacity: 0.5; }</style><defs><path id="curve" d="M0 0H10"/></defs>)";
    source += shape;
    source += "</svg>";
    EditorApp app;
    ASSERT_THAT(app.loadFromString(source), testing::IsTrue());
    const auto focus = ComputeStyleFocusAtSourceOffset(app.document().document(),
                                                       OffsetForNeedle(source, "opacity"));
    ASSERT_THAT(focus, testing::Optional(testing::_));
    EXPECT_THAT(FocusElementIds(focus->impactedElements), ElementsAre("target"));
    EXPECT_THAT(focus->reverseReferenceExpansionSuppressed, testing::IsFalse());
    EXPECT_THAT(focus->partition.resourceLimitExceeded, testing::IsFalse());
  }
}

TEST(FocusViewTest, DefinitionSubtreesDoNotBecomeCanvasSelectionFromStyleFocus) {
  for (const std::string_view container :
       {"defs", "clipPath", "mask", "pattern", "symbol", "marker"}) {
    SCOPED_TRACE(container);
    std::string source =
        R"(<svg xmlns="http://www.w3.org/2000/svg"><style>.hit { opacity: 0.5; }</style><)";
    source += container;
    source += R"( id="resource"><rect id="definition" class="hit" width="2" height="2"/></)";
    source += container;
    source += "></svg>";
    EditorApp app;
    ASSERT_THAT(app.loadFromString(source), testing::IsTrue());
    const auto focus = ComputeStyleFocusAtSourceOffset(app.document().document(),
                                                       OffsetForNeedle(source, "opacity"));
    ASSERT_THAT(focus, testing::Optional(testing::_));
    EXPECT_THAT(focus->impactedElements, IsEmpty());
    EXPECT_THAT(focus->reverseReferenceExpansionSuppressed, testing::IsFalse());
    EXPECT_THAT(focus->partition.referenceColor, IsEmpty());
    EXPECT_THAT(focus->partition.referenceLinks, IsEmpty());
  }
}

TEST(FocusViewTest, UnrelatedStylesheetResourcesDoNotEnterTheSelectionSummary) {
  constexpr std::string_view source =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg">
  <style>.hit { fill: url(#paint); }</style>
  <style>.other { fill: url(#unrelated); }</style>
  <defs>
    <linearGradient id="paint"><stop offset="0"/></linearGradient>
    <linearGradient id="unrelated"><stop offset="1"/></linearGradient>
  </defs>
  <rect id="target" class="hit"/>
  <rect id="peer" class="other"/>
</svg>)svg";
  EditorApp app;
  ASSERT_THAT(app.loadFromString(source), testing::IsTrue());
  const auto target = app.document().document().querySelector("#target");
  ASSERT_THAT(target, testing::Optional(testing::_));
  const std::vector<svg::SVGElement> selected{*target};
  const auto summary = ComputeReferenceHighlightSummary(app.document().document(), selected);
  EXPECT_THAT(FocusElementIds(summary.referencedElements), ElementsAre("paint"));
  EXPECT_THAT(summary.referencingElements, IsEmpty());
  const auto partition = ComputeFocusPartition(app.document().document(), *target);
  EXPECT_THAT(partition.fullColor, ElementsAre(LineRangeIs(7, 8)));
  EXPECT_THAT(partition.referenceColor, ElementsAre(LineRangeIs(1, 2), LineRangeIs(4, 5)));
  EXPECT_THAT(
      partition.referenceLinks,
      testing::UnorderedElementsAre(
          ReferenceLinkIs(PointForOpeningTagEnd(source, R"(<rect id="target")"),
                          PointForNeedle(source, ".hit")),
          ReferenceLinkIs(PointForNeedle(source, "#paint"), PointForAuthoredId(source, "paint"))));
}

TEST(FocusViewTest, ReverseCssFanoutExpandsFiveAndSummarizesSixWithoutLosingTheCount) {
  for (const std::size_t count : {5u, 6u}) {
    SCOPED_TRACE(count);
    std::string source =
        R"svg(<svg xmlns="http://www.w3.org/2000/svg">
  <style>.hit { fill: url(#paint); }</style>
  <defs><linearGradient id="paint"><stop offset="0"/></linearGradient></defs>
)svg";
    std::vector<std::string> expectedIds;
    for (std::size_t i = 0; i < count; ++i) {
      const std::string id = "user" + std::to_string(i);
      expectedIds.push_back(id);
      source += "  <rect id='" + id + "' class='hit'/>\n";
    }
    source += "</svg>";
    EditorApp app;
    ASSERT_THAT(app.loadFromString(source), testing::IsTrue());
    const auto paint = app.document().document().querySelector("#paint");
    ASSERT_THAT(paint, testing::Optional(testing::_));
    const std::vector<svg::SVGElement> selected{*paint};
    const auto summary = ComputeReferenceHighlightSummary(app.document().document(), selected);
    EXPECT_THAT(FocusElementIds(summary.referencingElements),
                testing::UnorderedElementsAreArray(expectedIds));
    EXPECT_THAT(summary.referencedElements, IsEmpty());
    EXPECT_THAT(summary.totalCount(), testing::Eq(count));
    const auto partition = ComputeFocusPartition(app.document().document(), *paint);
    EXPECT_THAT(partition.resourceLimitExceeded, testing::IsFalse());
    if (count == 5u) {
      EXPECT_THAT(partition.referenceColor, ElementsAre(LineRangeIs(1, 2), LineRangeIs(3, 8)));
      EXPECT_THAT(partition.referenceLinks, testing::SizeIs(6u));
    } else {
      EXPECT_THAT(partition.referenceColor, IsEmpty());
      EXPECT_THAT(partition.referenceLinks, IsEmpty());
      EXPECT_THAT(partition.hidden, ElementsAre(LineRangeIs(1, 2), LineRangeIs(3, 9)));
    }
  }
}

TEST(FocusViewTest, WideDocumentSummaryReportsIndexTruncationAndKeepsItsLimits) {
  std::string source =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg"><defs><linearGradient id="paint"/></defs><rect id="target" fill="url(#paint)"/>)svg";
  for (std::size_t i = 0; i < kMaximumFocusElements; ++i) {
    source += "<rect id='user" + std::to_string(i) + "' fill='url(#paint)'/>";
  }
  source += "</svg>";
  EditorApp app;
  ASSERT_THAT(app.loadFromString(source), testing::IsTrue());
  const auto target = app.document().document().querySelector("#target");
  ASSERT_THAT(target, testing::Optional(testing::_));
  const std::vector<svg::SVGElement> selected{*target};
  const auto summary = ComputeReferenceHighlightSummary(app.document().document(), selected);
  EXPECT_THAT(summary.resourceLimitExceeded, testing::IsTrue());
  EXPECT_THAT(summary.traversalWork,
              testing::AllOf(testing::Gt(0u), testing::Le(kMaximumFocusTraversalWork)));
  EXPECT_THAT(summary.referencedElements, testing::SizeIs(testing::Le(kMaximumFocusElements)));
  EXPECT_THAT(summary.referencingElements, testing::SizeIs(testing::Le(kMaximumFocusElements)));
  EXPECT_THAT(app.document().document().source(), testing::Eq(source));
}

TEST(FocusViewTest, ExcessMatchedRulesBoundTheConnectorsAndReportTruncation) {
  std::string source = "<svg xmlns='http://www.w3.org/2000/svg'>\n<style>\n";
  for (std::size_t i = 0; i <= kMaximumFocusElements; ++i) {
    source += ".hit { opacity: 0.5; }\n";
  }
  source += "</style>\n<rect id='target' class='hit'/>\n</svg>";
  EditorApp app;
  ASSERT_THAT(app.loadFromString(source), testing::IsTrue());
  const auto target = app.document().document().querySelector("#target");
  ASSERT_THAT(target, testing::Optional(testing::_));
  const auto partition = ComputeFocusPartition(app.document().document(), *target);
  EXPECT_THAT(partition.resourceLimitExceeded, testing::IsTrue());
  EXPECT_THAT(partition.fullColor,
              ElementsAre(LineRangeIs(static_cast<int>(kMaximumFocusElements + 4u),
                                      static_cast<int>(kMaximumFocusElements + 5u))));
  EXPECT_THAT(partition.referenceLinks, testing::SizeIs(testing::Le(kMaximumFocusReferenceLinks)));
  EXPECT_THAT(partition.referenceColor, testing::Not(IsEmpty()));
  EXPECT_THAT(partition.traversalWork, testing::Le(kMaximumFocusTraversalWork));
  EXPECT_THAT(app.document().document().source(), testing::Eq(source));
}

TEST(FocusViewTest, DeepSelectedGroupReportsDepthTruncationWithoutChangingItsSource) {
  const std::string source = DeepFocusGroupSvg();
  auto document = ParseDeepFocusSvg(source);
  ASSERT_THAT(document, testing::Optional(testing::_));
  const auto target = document->querySelector("#target");
  ASSERT_THAT(target, testing::Optional(testing::_));
  const auto partition = ComputeFocusPartition(*document, *target);
  EXPECT_THAT(partition.resourceLimitExceeded, testing::IsTrue());
  EXPECT_THAT(partition.fullColor, ElementsAre(LineRangeIs(0, 1)));
  EXPECT_THAT(partition.traversalWork,
              testing::AllOf(testing::Gt(0u), testing::Le(kMaximumFocusTraversalWork)));
  EXPECT_THAT(partition.referenceLinks, IsEmpty());
  EXPECT_THAT(document->source(), testing::Eq(source));
}

TEST(FocusViewTest, DeepSelectedGroupSummaryReportsDepthTruncation) {
  const std::string source = DeepFocusGroupSvg();
  auto document = ParseDeepFocusSvg(source);
  ASSERT_THAT(document, testing::Optional(testing::_));
  const auto target = document->querySelector("#target");
  ASSERT_THAT(target, testing::Optional(testing::_));
  const std::vector<svg::SVGElement> selected{*target};
  const auto summary = ComputeReferenceHighlightSummary(*document, selected);
  EXPECT_THAT(summary.resourceLimitExceeded, testing::IsTrue());
  EXPECT_THAT(summary.traversalWork,
              testing::AllOf(testing::Gt(0u), testing::Le(kMaximumFocusTraversalWork)));
  EXPECT_THAT(summary.referencedElements, IsEmpty());
  EXPECT_THAT(summary.referencingElements, IsEmpty());
  EXPECT_THAT(document->source(), testing::Eq(source));
}

TEST(FocusViewTest, LargestSupportedLineIndexStillProducesTheExactFocusPartition) {
  std::string source = "<svg xmlns='http://www.w3.org/2000/svg'>\n<rect id='target'/>";
  source.append(kMaximumFocusLineStarts - 2u, '\n');
  source += "</svg>";
  EditorApp app;
  ASSERT_THAT(app.loadFromString(source), testing::IsTrue());
  const auto target = app.document().document().querySelector("#target");
  ASSERT_THAT(target, testing::Optional(testing::_));
  const auto partition = ComputeFocusPartition(app.document().document(), *target);
  EXPECT_THAT(partition.resourceLimitExceeded, testing::IsFalse());
  EXPECT_THAT(partition.fullColor, ElementsAre(LineRangeIs(1, 2)));
  EXPECT_THAT(
      partition.dimmed,
      ElementsAre(LineRangeIs(0, 1), LineRangeIs(static_cast<int>(kMaximumFocusLineStarts - 1u),
                                                 static_cast<int>(kMaximumFocusLineStarts))));
  EXPECT_THAT(partition.hidden,
              ElementsAre(LineRangeIs(2, static_cast<int>(kMaximumFocusLineStarts - 1u))));
}

TEST(FocusViewTest, DomAttributeReflectionUpdatesTheReferenceSummaryAndConnector) {
  constexpr std::string_view source =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg">
  <defs><linearGradient id="paint"/><linearGradient id="accent"/></defs>
  <rect id="target" fill="url(#paint)"/>
</svg>)svg";
  EditorApp app;
  ASSERT_THAT(app.loadFromString(source), testing::IsTrue());
  auto target = app.document().document().querySelector("#target");
  ASSERT_THAT(target, testing::Optional(testing::_));
  const std::vector<svg::SVGElement> selected{*target};
  EXPECT_THAT(
      FocusElementIds(
          ComputeReferenceHighlightSummary(app.document().document(), selected).referencedElements),
      ElementsAre("paint"));
  target->setAttribute("fill", "url(#accent)");
  const auto summary = ComputeReferenceHighlightSummary(app.document().document(), selected);
  EXPECT_THAT(FocusElementIds(summary.referencedElements), ElementsAre("accent"));
  EXPECT_THAT(summary.referencingElements, IsEmpty());
  const std::string_view reflected = app.document().document().source();
  EXPECT_THAT(reflected, testing::HasSubstr("fill=\"url(#accent)\""));
  const auto partition = ComputeFocusPartition(app.document().document(), *target);
  EXPECT_THAT(partition.referenceLinks,
              ElementsAre(ReferenceLinkIs(PointForNeedle(reflected, "#accent"),
                                          PointForAuthoredId(reflected, "accent"))));
}

TEST(FocusViewTest, ElementAndStyleFocusRespectReentrantConcurrentDocumentReadAccess) {
  EditorApp app;
  ASSERT_THAT(app.loadFromString(kCssReferencedSvg), testing::IsTrue());
  svg::SVGDocument& document = app.document().document();
  document.setThreadingMode(svg::ThreadingMode::ConcurrentDom);
  const auto access = document.readAccess();
  const auto target = document.querySelector("#target");
  ASSERT_THAT(target, testing::Optional(testing::_));
  const auto elementFocus = ComputeFocusPartition(document, *target);
  EXPECT_THAT(elementFocus.fullColor, ElementsAre(LineRangeIs(8, 9)));
  const auto styleFocus =
      ComputeStyleFocusAtSourceOffset(document, OffsetForNeedle(kCssReferencedSvg, "fill"));
  ASSERT_THAT(styleFocus, testing::Optional(testing::_));
  EXPECT_THAT(FocusElementIds(styleFocus->impactedElements), ElementsAre("target"));
  const std::vector<svg::SVGElement> selected{*target};
  EXPECT_THAT(
      FocusElementIds(ComputeReferenceHighlightSummary(document, selected).referencedElements),
      ElementsAre("paint"));
  EXPECT_THAT(document.source(), testing::Eq(kCssReferencedSvg));
}

TEST(FocusViewTest, OversizedSelectionReportsElementTruncationAndRetainsBoundedSourceFocus) {
  constexpr std::size_t kSelectionCount = kMaximumFocusElements + 1u;
  std::string source = "<svg xmlns='http://www.w3.org/2000/svg'>\n";
  for (std::size_t i = 0; i < kSelectionCount; ++i) {
    source += "<rect id='selected" + std::to_string(i) + "' width='1' height='1'/>\n";
  }
  source += "</svg>";
  EditorApp app;
  ASSERT_THAT(app.loadFromString(source), testing::IsTrue());
  std::vector<svg::SVGElement> selection;
  for (auto child = app.document().document().svgElement().firstChild(); child.has_value();
       child = child->nextSibling()) {
    selection.push_back(*child);
  }
  ASSERT_THAT(selection, testing::SizeIs(kSelectionCount));
  const FocusPartition partition = ComputeFocusPartition(app.document().document(), selection);
  EXPECT_THAT(partition.resourceLimitExceeded, testing::IsTrue());
  EXPECT_THAT(partition.fullColor, testing::Not(IsEmpty()));
  EXPECT_THAT(partition.fullColor, testing::SizeIs(testing::Le(kMaximumFocusLineRanges)));
  EXPECT_THAT(partition.referenceLinks, IsEmpty());
  EXPECT_THAT(partition.traversalWork, testing::Le(kMaximumFocusTraversalWork));
  EXPECT_THAT(app.document().document().source(), testing::Eq(source));
}

}  // namespace
TEST(FocusViewTest, RepeatedRuleMatchesReuseParsingAndChargeCopiedUrlNames) {
  const auto work = [](std::size_t count, std::string_view value) {
    std::string source = "<svg xmlns='http://www.w3.org/2000/svg'><style>rect { --tokens: ";
    source += value;
    source += "; }</style><g id='group'>";
    for (std::size_t i = 0; i < count; ++i) {
      source += "<rect/>";
    }
    source += "</g></svg>";
    EditorApp app;
    EXPECT_TRUE(app.loadFromString(source));
    auto& document = app.document().document();
    const auto group = document.querySelector("#group");
    EXPECT_THAT(group, testing::Optional(testing::_));
    if (!group) {
      return std::size_t{};
    }
    const std::array selected{*group};
    const auto summary = ComputeReferenceHighlightSummary(document, selected);
    EXPECT_FALSE(summary.resourceLimitExceeded);
    EXPECT_THAT(summary.referencedElements, IsEmpty());
    return summary.traversalWork;
  };
  const auto extraWithTwoMatches = work(2, "0 1 2 3 4 5") - work(2, "0");
  const auto extraWithFiveMatches = work(5, "0 1 2 3 4 5") - work(5, "0");
  EXPECT_GT(extraWithTwoMatches, 0u);
  EXPECT_EQ(extraWithFiveMatches, extraWithTwoMatches);

  constexpr std::string_view shortUrl = "url(#a)";
  constexpr std::string_view longUrl = "url(#watercolor)";
  const auto urlWorkWithTwoMatches = work(2, longUrl) - work(2, shortUrl);
  const auto urlWorkWithFiveMatches = work(5, longUrl) - work(5, shortUrl);
  EXPECT_GE(urlWorkWithFiveMatches, urlWorkWithTwoMatches + 3 * (longUrl.size() - shortUrl.size()));
}

TEST(FocusViewTest, ReverseAttributeScansChargeBytesBeforeParsing) {
  const auto work = [](std::string_view attribute) {
    const std::string source =
        R"svg(<svg xmlns="http://www.w3.org/2000/svg"><defs><linearGradient id="paint"/></defs>)svg" +
        std::string("<rect ") + std::string(attribute) +
        R"svg(/><rect fill="url(#paint)"/></svg>)svg";
    EditorApp app;
    EXPECT_TRUE(app.loadFromString(source));
    auto& document = app.document().document();
    const auto paint = document.querySelector("#paint");
    EXPECT_THAT(paint, testing::Optional(testing::_));
    if (!paint) {
      return std::size_t{};
    }
    const auto partition = ComputeFocusPartition(document, *paint);
    EXPECT_FALSE(partition.resourceLimitExceeded);
    EXPECT_THAT(partition.referenceLinks,
                ElementsAre(ReferenceLinkIs(PointForNeedle(source, "#paint"),
                                            PointForAuthoredId(source, "paint"))));
    return partition.traversalWork;
  };

  for (const auto& [shortValue, longValue] :
       {std::pair{std::string_view(R"(style="fill:blue")"),
                  std::string_view(R"(style="fill:blue /* note */")")},
        std::pair{std::string_view(R"attr(fill="rgb(1,2,3)/*x*/")attr"),
                  std::string_view(R"attr(fill="rgb(1,2,3)/* note */")attr")},
        std::pair{std::string_view(R"(href="icon.svg")"),
                  std::string_view(R"(href="watercolor.svg")")}}) {
    SCOPED_TRACE(longValue);
    const auto baseline = work(shortValue);
    // Focus first discovers referring elements, then inspects them again to map the ropes.
    EXPECT_GE(work(longValue), baseline + 2 * (longValue.size() - shortValue.size()));
  }
}

TEST(FocusViewTest, CachedFallbackLookupsChargeNameBytesForEachSubject) {
  const auto work = [](std::string_view name, std::size_t count) {
    std::string source = "<svg xmlns='http://www.w3.org/2000/svg'><style>rect { fill: var(";
    source += name;
    source += ", url(#paint)); }</style><defs><linearGradient id='paint'/></defs><g>";
    for (std::size_t i = 0; i < count; ++i) {
      source += "<rect/>";
    }
    source += "</g></svg>";
    EditorApp app;
    EXPECT_THAT(app.loadFromString(source), testing::IsTrue());
    auto& document = app.document().document();
    const auto group = document.querySelector("g");
    EXPECT_THAT(group, testing::Optional(testing::_));
    if (!group) {
      return std::size_t{};
    }
    for (auto child = group->firstChild(); child; child = child->nextSibling()) {
      std::ignore = child->getComputedStyle();
    }
    const std::array selection{*group};
    const auto summary = ComputeReferenceHighlightSummary(document, selection);
    EXPECT_THAT(summary.resourceLimitExceeded, testing::IsFalse());
    EXPECT_THAT(FocusElementIds(summary.referencedElements), ElementsAre("paint"));
    return summary.traversalWork;
  };

  constexpr std::string_view shortName = "--ink";
  constexpr std::string_view longName = "--watercolor";
  const auto shortSingle = work(shortName, 1);
  const auto longSingle = work(longName, 1);
  EXPECT_GE(work(longName, 2) + shortSingle,
            work(shortName, 2) + longSingle + longName.size() - shortName.size());
}

TEST(FocusViewTest, IndexedFallbacksUseEachSubjectAndRefreshOnSourceEdit) {
  constexpr std::string_view source = R"SVG(<svg xmlns="http://www.w3.org/2000/svg">
<style>rect { fill:var(--ink, var(--second, url(#paint))); }</style>
<defs><linearGradient id="paint"/><linearGradient id="alternate"/></defs>
<g id="group"><rect id="set" style="--ink:blue"/><rect id="missing"/></g>
</svg>)SVG";
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(source));
  auto& document = app.document().document();
  const auto set = document.querySelector("#set");
  const auto missing = document.querySelector("#missing");
  const auto paint = document.querySelector("#paint");
  ASSERT_THAT(set, testing::Optional(testing::_));
  ASSERT_THAT(missing, testing::Optional(testing::_));
  ASSERT_THAT(paint, testing::Optional(testing::_));
  std::ignore = set->getComputedStyle();
  std::ignore = missing->getComputedStyle();
  const std::array chosen{*set, *missing};
  EXPECT_THAT(
      FocusElementIds(ComputeReferenceHighlightSummary(document, chosen).referencedElements),
      ElementsAre("paint"));
  const std::array reverse{*paint};
  EXPECT_THAT(
      FocusElementIds(ComputeReferenceHighlightSummary(document, reverse).referencingElements),
      ElementsAre("missing"));

  const auto start = source.find("#paint");
  const auto edit = document.applySourceEdit({
      .range = {FileOffset::Offset(start), FileOffset::Offset(start + 6)},
      .replacement = "#alternate",
      .sourceVersion = document.sourceVersion(),
  });
  ASSERT_TRUE(edit.applied);
  std::ignore = set->getComputedStyle();
  std::ignore = missing->getComputedStyle();
  EXPECT_THAT(
      FocusElementIds(ComputeReferenceHighlightSummary(document, chosen).referencedElements),
      ElementsAre("alternate"));
  EXPECT_THAT(ComputeReferenceHighlightSummary(document, reverse).referencingElements, IsEmpty());
}

TEST(FocusViewTest, ReferencesFollowTheDecodedIdNextToTheLiteralOne) {
  constexpr std::string_view source = R"SVG(<svg xmlns="http://www.w3.org/2000/svg">
<style>.sheet { fill: url(#a%20b) } .literal { fill: url(#a%2520b) }</style>
<defs>
<linearGradient id="a b"/>
<linearGradient id="a%20b"/>
</defs>
<use id="href" href=" #a%20b "/>
<rect id="attribute" fill="url(#a%20b)"/>
<rect id="style" style="stroke: url( ' #a%20b ' )"/>
<rect id="rule" class="sheet"/>
<use id="literal-href" href="#a%2520b"/>
<rect id="literal-rule" class="literal"/>
</svg>)SVG";
  EditorApp app;
  ASSERT_THAT(app.loadFromString(source), testing::IsTrue());
  auto& document = app.document().document();
  for (const auto& [selector, id] :
       std::vector<std::pair<std::string_view, std::string_view>>{{"#href", "a b"},
                                                                  {"#attribute", "a b"},
                                                                  {"#style", "a b"},
                                                                  {"#rule", "a b"},
                                                                  {"#literal-href", "a%20b"},
                                                                  {"#literal-rule", "a%20b"}}) {
    SCOPED_TRACE(selector);
    const auto target = document.querySelector(selector);
    ASSERT_THAT(target, testing::Optional(testing::_));
    std::ignore = target->getComputedStyle();
    const std::array chosen{*target};
    EXPECT_THAT(
        FocusElementIds(ComputeReferenceHighlightSummary(document, chosen).referencedElements),
        ElementsAre(id));
    // A link from an href ends after the tag of the element, one from CSS at its id.
    const SourcePoint to =
        target->hasAttribute("href")
            ? PointForOpeningTagEnd(source, "<linearGradient id=\"" + std::string(id) + "\"")
            : PointForAuthoredId(source, id);
    EXPECT_THAT(ComputeFocusPartition(document, *target).referenceLinks,
                testing::Contains(Field("to", &FocusReferenceLink::to, SourcePointIs(to))));
  }

  const std::array spaced{*document.querySelector("linearGradient")};
  EXPECT_THAT(
      FocusElementIds(ComputeReferenceHighlightSummary(document, spaced).referencingElements),
      testing::UnorderedElementsAre("href", "attribute", "style", "rule"));

  // The link starts at the reference as it is written.
  EXPECT_THAT(ComputeFocusPartition(document, *document.querySelector("#href")).referenceLinks,
              testing::Contains(
                  ReferenceLinkIs(PointForNeedleAfter(source, "#a%20b", "href=\""),
                                  PointForOpeningTagEnd(source, "<linearGradient id=\"a b\""))));
}

TEST(FocusViewTest, AnimatedHrefValuesLinkToTheirElements) {
  constexpr std::string_view source = R"SVG(<svg xmlns="http://www.w3.org/2000/svg">
<defs>
<g id="a"/>
<g id="b"/>
</defs>
<use id="u" href="#a">
<animate id="list" attributeName="href" values="#a; &#35;b"/>
<set id="set" attributeName="href" to="#b"/>
<animate id="color" attributeName="fill" values="#a;#b"/>
</use>
</svg>)SVG";
  EditorApp app;
  ASSERT_THAT(app.loadFromString(source), testing::IsTrue());
  auto& document = app.document().document();
  const auto referencedBy = [&document](std::string_view selector) {
    const std::array chosen{*document.querySelector(selector)};
    return FocusElementIds(ComputeReferenceHighlightSummary(document, chosen).referencedElements);
  };
  EXPECT_THAT(referencedBy("#list"), testing::UnorderedElementsAre("a", "b"));
  EXPECT_THAT(referencedBy("#set"), ElementsAre("b"));
  EXPECT_THAT(referencedBy("#color"), IsEmpty());

  const std::array drawing{*document.querySelector("#b")};
  EXPECT_THAT(
      FocusElementIds(ComputeReferenceHighlightSummary(document, drawing).referencingElements),
      testing::UnorderedElementsAre("list", "set"));

  // Each link starts at the reference as it is written.
  EXPECT_THAT(
      ComputeFocusPartition(document, *document.querySelector("#list")).referenceLinks,
      testing::IsSupersetOf({ReferenceLinkIs(PointForNeedleAfter(source, "#a", "values=\""),
                                             PointForOpeningTagEnd(source, "<g id=\"a\"")),
                             ReferenceLinkIs(PointForNeedleAfter(source, "&#35;b", "values=\""),
                                             PointForOpeningTagEnd(source, "<g id=\"b\""))}));
}

TEST(FocusViewTest, AnAnimatedHrefTrackLinksOnceToEachElement) {
  constexpr std::string_view source = R"SVG(<svg xmlns="http://www.w3.org/2000/svg">
<defs>
<g id="b"/>
</defs>
<use id="u">
<animate id="list" attributeName="href" values="#b;#a;#b;#b;#b;#b;#b"/>
</use>
</svg>)SVG";
  EditorApp app;
  ASSERT_THAT(app.loadFromString(source), testing::IsTrue());
  auto& document = app.document().document();
  EXPECT_THAT(ComputeFocusPartition(document, *document.querySelector("#b")).referenceLinks,
              ElementsAre(ReferenceLinkIs(PointForNeedleAfter(source, "#b", "values=\""),
                                          PointForOpeningTagEnd(source, "<g id=\"b\""))));
}

TEST(FocusViewTest, AnimatedDataUrlsDoNotUseUpTheTraversalWork) {
  const std::string data = "data:image/png;base64," + std::string(kMaximumFocusTraversalWork, 'A');
  const std::string source = R"SVG(<svg xmlns="http://www.w3.org/2000/svg">
<defs><g id="b"/></defs>
<image><animate attributeName="href" to=")SVG" +
                             data + R"SVG("/></image>
<use id="u" href="#b"/>
</svg>)SVG";
  EditorApp app;
  ASSERT_THAT(app.loadFromString(source), testing::IsTrue());
  auto& document = app.document().document();
  const std::array drawing{*document.querySelector("#b")};
  EXPECT_THAT(
      FocusElementIds(ComputeReferenceHighlightSummary(document, drawing).referencingElements),
      ElementsAre("u"));
}

TEST(FocusViewTest, EncodedInlineReferencesPreserveAuthoredRopeEndpoints) {
  constexpr std::string_view source = R"SVG(<svg xmlns="http://www.w3.org/2000/svg">
<defs><linearGradient id="paint"/></defs>
<rect id="target" style="fill:url(#p&#97;int); stroke:url(#p&#97;int)"/>
</svg>)SVG";
  EditorApp app;
  ASSERT_TRUE(app.loadFromString(source));
  auto& document = app.document().document();
  const auto target = document.querySelector("#target");
  ASSERT_THAT(target, testing::Optional(testing::_));
  const auto partition = ComputeFocusPartition(document, *target);
  EXPECT_FALSE(partition.resourceLimitExceeded);
  const auto destination = PointForAuthoredId(source, "paint");
  for (const auto prefix : {"fill:url(", "stroke:url("}) {
    EXPECT_THAT(partition.referenceLinks,
                testing::Contains(ReferenceLinkIs(PointForNeedleAfter(source, "#p&#97;int", prefix),
                                                  destination)));
  }
}

TEST(FocusViewTest, HiddenLineRangesEmitExactGapsAcrossThousandsOfDisjointSelections) {
  constexpr int kSelectedCount = 1000;
  std::string source = "<svg xmlns=\"http://www.w3.org/2000/svg\">\n";
  for (int i = 0; i < kSelectedCount; ++i) {
    source += "  <rect id=\"sel" + std::to_string(i) + "\" width=\"1\" height=\"1\"/>\n";
    source += "  <rect id=\"hid" + std::to_string(i) + "\" width=\"1\" height=\"1\"/>\n";
  }
  source += "</svg>";

  EditorApp app;
  ASSERT_TRUE(app.loadFromString(source));
  auto& document = app.document().document();

  std::vector<svg::SVGElement> selected;
  selected.reserve(kSelectedCount);
  for (int i = 0; i < kSelectedCount; ++i) {
    const auto elem = document.querySelector("#sel" + std::to_string(i));
    ASSERT_THAT(elem, testing::Optional(testing::_));
    selected.push_back(*elem);
  }

  const FocusPartition partition = ComputeFocusPartition(document, selected);
  EXPECT_FALSE(partition.resourceLimitExceeded);
  EXPECT_EQ(partition.fullColor.size(), static_cast<std::size_t>(kSelectedCount));
  EXPECT_EQ(partition.hidden.size(), static_cast<std::size_t>(kSelectedCount));
  for (int i = 0; i < kSelectedCount; ++i) {
    const int expectedSelectedLine = 1 + i * 2;
    const int expectedHiddenLine = 2 + i * 2;
    EXPECT_THAT(partition.fullColor[i],
                LineRangeIs(expectedSelectedLine, expectedSelectedLine + 1));
    EXPECT_THAT(partition.hidden[i], LineRangeIs(expectedHiddenLine, expectedHiddenLine + 1));
  }
}

TEST(FocusViewTest, StyleFocusSharesQueryBudgetAcrossElementsAndSetsResourceLimitExceeded) {
  // Each individual element's style query stays well below the 4M-step per-query ceiling,
  // while the aggregate across all elements in one ComputeStyleFocusAtSourceOffset call exceeds
  // the shared SVGStyleQueryBudget and stops cleanly.
  std::string source = "<svg xmlns=\"http://www.w3.org/2000/svg\">\n<style>\n";
  const std::string longPrefix = "b" + std::string(16383, 'a');
  for (int r = 0; r < 100; ++r) {
    source += "rect[data-p^=\"" + longPrefix + "\"] { fill: red; }\n";
  }
  source += "#target { fill: blue; }\n</style>\n";

  const std::string attrValue = "c" + std::string(16383, 'a');
  for (int i = 0; i < 200; ++i) {
    source += "<rect data-p=\"" + attrValue + "\" width=\"1\" height=\"1\"/>\n";
  }
  source += "<rect id=\"target\" width=\"1\" height=\"1\"/>\n</svg>";

  EditorApp app;
  ASSERT_TRUE(app.loadFromString(source));
  auto& document = app.document().document();

  const std::optional<StyleFocus> focus =
      ComputeStyleFocusAtSourceOffset(document, OffsetForNeedle(source, "#target"));
  ASSERT_THAT(focus, testing::Optional(testing::_));
  EXPECT_THAT(focus->partition.resourceLimitExceeded, testing::IsTrue());
  EXPECT_THAT(focus->reverseReferenceExpansionSuppressed, testing::IsTrue());
  EXPECT_THAT(focus->impactedElements, IsEmpty());
}

TEST(FocusViewTest, StyleFocusRespectsTraversalDepthLimitWhenScanningImpactedElements) {
  std::string source =
      "<svg xmlns=\"http://www.w3.org/2000/svg\">\n<style>\nrect { fill: green; }\n</style>\n";
  for (std::size_t i = 0; i <= kMaximumFocusTraversalDepth; ++i) {
    source += "<g>";
  }
  source += "<rect width=\"1\" height=\"1\"/>";
  for (std::size_t i = 0; i <= kMaximumFocusTraversalDepth; ++i) {
    source += "</g>";
  }
  source += "\n</svg>";

  ParseWarningSink warnings = ParseWarningSink::Disabled();
  svg::parser::SVGParser::Options options;
  options.maximumTreeDepth = kMaximumFocusTraversalDepth + 8u;
  auto parsed = svg::parser::SVGParser::ParseSVG(source, warnings, options);
  ASSERT_FALSE(parsed.hasError());
  svg::SVGDocument document = std::move(parsed.result());

  const std::optional<StyleFocus> focus =
      ComputeStyleFocusAtSourceOffset(document, OffsetForNeedle(source, "rect {"));
  ASSERT_THAT(focus, testing::Optional(testing::_));
  EXPECT_THAT(focus->partition.resourceLimitExceeded, testing::IsTrue());
  EXPECT_THAT(focus->reverseReferenceExpansionSuppressed, testing::IsTrue());
  EXPECT_THAT(focus->impactedElements, IsEmpty());
}

struct FocusGraphProbeRatios {
  double visitedElementsPerElement = 0;
  double elementReferenceKeysPerLink = 0;
  double cssLinkKeysPerLink = 0;
  double cssRuleIndexPerRule = 0;
};

std::ostream& operator<<(std::ostream& os, const FocusGraphProbeRatios& ratios) {
  return os << "{visitedElementsPerElement=" << ratios.visitedElementsPerElement
            << ", elementReferenceKeysPerLink=" << ratios.elementReferenceKeysPerLink
            << ", cssLinkKeysPerLink=" << ratios.cssLinkKeysPerLink
            << ", cssRuleIndexPerRule=" << ratios.cssRuleIndexPerRule << "}";
}

FocusGraphProbeRatios MeasureFocusGraphProbeRatios(int itemCount) {
  std::string source = "<svg xmlns=\"http://www.w3.org/2000/svg\">\n<style>\n";
  for (int i = 0; i < itemCount; ++i) {
    source += ".r" + std::to_string(i) + " { stroke: url(#p" + std::to_string(i) + "); }\n";
  }
  source += "</style>\n<defs>\n";
  for (int i = 0; i < itemCount; ++i) {
    source += "<linearGradient id=\"p" + std::to_string(i) + "\"/>\n";
  }
  source += "</defs>\n";
  for (int i = 0; i < itemCount; ++i) {
    source += "<rect id=\"e" + std::to_string(i) + "\" class=\"r" + std::to_string(i) +
              "\" fill=\"url(#p" + std::to_string(i) + ")\"/>\n";
  }
  source += "</svg>";

  ParseWarningSink warnings = ParseWarningSink::Disabled();
  auto parsed = svg::parser::SVGParser::ParseSVG(source, warnings);
  EXPECT_FALSE(parsed.hasError());
  if (parsed.hasError()) {
    return {};
  }
  svg::SVGDocument document = std::move(parsed.result());
  std::vector<svg::SVGElement> selected;
  selected.reserve(static_cast<std::size_t>(itemCount));
  for (std::optional<svg::SVGElement> child = document.svgElement().firstChild(); child.has_value();
       child = child->nextSibling()) {
    if (child->tagName().name == "rect") {
      selected.push_back(*child);
    }
  }
  EXPECT_EQ(selected.size(), static_cast<std::size_t>(itemCount));

  ResetFocusLookupProbesForTesting();
  const FocusPartition partition = ComputeFocusPartition(document, selected);
  EXPECT_THAT(partition.resourceLimitExceeded, testing::IsFalse());

  const FocusLookupProbes probes = FocusLookupProbesForTesting();
  const double count = static_cast<double>(itemCount);
  return {
      .visitedElementsPerElement = static_cast<double>(probes.visitedElements) / (2.0 * count),
      .elementReferenceKeysPerLink =
          static_cast<double>(probes.elementReferenceKeys) / (2.0 * count),
      .cssLinkKeysPerLink = static_cast<double>(probes.cssLinkKeys) / count,
      .cssRuleIndexPerRule = static_cast<double>(probes.cssRuleIndex) / count,
  };
}

double MeasureFocusVariableGroupProbesPerElement(int elementCount) {
  std::string source = "<svg xmlns=\"http://www.w3.org/2000/svg\" style=\"--c: red\">\n";
  for (int i = 0; i < elementCount; ++i) {
    source += "<rect fill=\"var(--c)\" stroke=\"var(--c)\" width=\"1\" height=\"1\"/>\n";
  }
  source += "</svg>";

  ParseWarningSink warnings = ParseWarningSink::Disabled();
  auto parsed = svg::parser::SVGParser::ParseSVG(source, warnings);
  EXPECT_FALSE(parsed.hasError());
  if (parsed.hasError()) {
    return 0;
  }
  svg::SVGDocument document = std::move(parsed.result());
  std::vector<svg::SVGElement> selected;
  selected.reserve(static_cast<std::size_t>(elementCount));
  for (std::optional<svg::SVGElement> child = document.svgElement().firstChild(); child.has_value();
       child = child->nextSibling()) {
    selected.push_back(*child);
  }
  EXPECT_EQ(selected.size(), static_cast<std::size_t>(elementCount));

  ResetFocusLookupProbesForTesting();
  const FocusPartition partition = ComputeFocusPartition(document, selected);
  EXPECT_THAT(partition.resourceLimitExceeded, testing::IsFalse());
  return static_cast<double>(FocusLookupProbesForTesting().variableGroupIndices) /
         static_cast<double>(elementCount);
}

TEST(FocusViewTest, PerElementTableLookupsDoNotGrowWithTheDocument) {
  constexpr double kMaximumProbesPerItem = 8.0;
  for (const int itemCount : {80, 320}) {
    SCOPED_TRACE(testing::Message() << itemCount << " referenced focus items");
    const FocusGraphProbeRatios ratios = MeasureFocusGraphProbeRatios(itemCount);
    const std::string prefix = "graph_" + std::to_string(itemCount) + "_";
    RecordProperty(prefix + "visitedElementsPerElement",
                   std::to_string(ratios.visitedElementsPerElement));
    RecordProperty(prefix + "elementReferenceKeysPerLink",
                   std::to_string(ratios.elementReferenceKeysPerLink));
    RecordProperty(prefix + "cssLinkKeysPerLink", std::to_string(ratios.cssLinkKeysPerLink));
    RecordProperty(prefix + "cssRuleIndexPerRule", std::to_string(ratios.cssRuleIndexPerRule));
    EXPECT_THAT(
        ratios,
        AllOf(Field("visitedElementsPerElement", &FocusGraphProbeRatios::visitedElementsPerElement,
                    testing::Le(kMaximumProbesPerItem)),
              Field("elementReferenceKeysPerLink",
                    &FocusGraphProbeRatios::elementReferenceKeysPerLink,
                    testing::Le(kMaximumProbesPerItem)),
              Field("cssLinkKeysPerLink", &FocusGraphProbeRatios::cssLinkKeysPerLink,
                    testing::Le(kMaximumProbesPerItem)),
              Field("cssRuleIndexPerRule", &FocusGraphProbeRatios::cssRuleIndexPerRule,
                    testing::Le(kMaximumProbesPerItem))));
  }

  for (const int elementCount : {40, 160}) {
    SCOPED_TRACE(testing::Message() << elementCount << " variable-using elements");
    const double probesPerElement = MeasureFocusVariableGroupProbesPerElement(elementCount);
    RecordProperty("vars_" + std::to_string(elementCount) + "_variableGroupsPerElement",
                   std::to_string(probesPerElement));
    EXPECT_THAT(probesPerElement, testing::Le(kMaximumProbesPerItem));
  }
}

}  // namespace donner::editor
