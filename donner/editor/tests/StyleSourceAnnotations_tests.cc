#include "donner/editor/StyleSourceAnnotations.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <optional>
#include <string>
#include <string_view>

#include "donner/base/ParseWarningSink.h"
#include "donner/base/xml/XMLNode.h"
#include "donner/svg/DocumentState.h"
#include "donner/svg/parser/SVGParser.h"
#include "donner/svg/properties/PropertyRegistry.h"

namespace donner::editor {
namespace {

svg::SVGDocument ParseSvg(std::string_view source) {
  ParseWarningSink sink;
  auto result = svg::parser::SVGParser::ParseSVG(source, sink);
  EXPECT_FALSE(result.hasError());
  return std::move(result).result();
}

std::string_view SourceForContribution(std::string_view source,
                                       const StyleSourceContribution& contribution) {
  return source.substr(contribution.sourceRange.start,
                       contribution.sourceRange.end - contribution.sourceRange.start);
}

std::string_view SourceForRange(std::string_view source, SourceByteRange range) {
  return source.substr(range.start, range.end - range.start);
}

const StyleSourceContribution* FindContribution(const StyleSourceAnnotations& annotations,
                                                StyleContributionKind kind,
                                                std::string_view propertyName,
                                                std::string_view sourceNeedle,
                                                std::string_view source) {
  for (const StyleSourceContribution& contribution : annotations.contributions) {
    if (contribution.kind == kind && contribution.propertyName == propertyName &&
        SourceForContribution(source, contribution).find(sourceNeedle) != std::string_view::npos) {
      return &contribution;
    }
  }

  return nullptr;
}

TEST(StyleSourceAnnotations, CascadePriorityUserAgentStyleDisplaySuppressesAuthoredWinners) {
  constexpr std::string_view source =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="8" height="8">
    <rect width="4" height="8"/>
    <style id="sheet" display="inline" style="display: inline !important">
      #sheet { display: inline !important; }
      rect { fill: red; }
    </style>
  </svg>)svg";
  auto document = ParseSvg(source);
  auto stylesheet = document.querySelector("#sheet");
  ASSERT_TRUE(stylesheet);
  EXPECT_EQ(stylesheet->getComputedStyle().display.get(), svg::Display::None);
  const auto annotations = ComputeStyleSourceAnnotations(document, source);
  const auto* inlineDisplay =
      FindContribution(annotations, StyleContributionKind::InlineStyleDeclaration, "display",
                       "display: inline", source);
  const auto* stylesheetDisplay =
      FindContribution(annotations, StyleContributionKind::StylesheetDeclaration, "display",
                       "display: inline", source);
  const auto* presentationDisplay = FindContribution(
      annotations, StyleContributionKind::PresentationAttribute, "display", "display=", source);
  ASSERT_NE(inlineDisplay, nullptr);
  ASSERT_NE(stylesheetDisplay, nullptr);
  ASSERT_NE(presentationDisplay, nullptr);
  EXPECT_FALSE(inlineDisplay->effective);
  EXPECT_FALSE(stylesheetDisplay->effective);
  EXPECT_FALSE(presentationDisplay->effective);
  for (const auto& contribution : annotations.contributions) {
    EXPECT_LT(contribution.sourceRange.start, contribution.sourceRange.end);
    EXPECT_LE(contribution.sourceRange.end, source.size());
  }
}

TEST(StyleSourceAnnotations, CascadePriorityImportantSelectorsKeepAbcInBothOrders) {
  const std::string high = "#target { fill: #ff0000 !important; }";
  const std::string low = "rect { fill: #0000ff !important; }";
  for (const bool highFirst : {false, true}) {
    const std::string source =
        "<svg xmlns='http://www.w3.org/2000/svg' width='8' height='8'><style>" +
        (highFirst ? high + low : low + high) +
        "</style><rect id='target' width='8' height='8'/></svg>";
    auto document = ParseSvg(source);
    const auto annotations = ComputeStyleSourceAnnotations(document, source);
    const auto* red = FindContribution(annotations, StyleContributionKind::StylesheetDeclaration,
                                       "fill", "fill: #ff0000", source);
    const auto* blue = FindContribution(annotations, StyleContributionKind::StylesheetDeclaration,
                                        "fill", "fill: #0000ff", source);
    ASSERT_NE(red, nullptr);
    ASSERT_NE(blue, nullptr);
    EXPECT_TRUE(red->effective) << highFirst;
    EXPECT_FALSE(blue->effective) << highFirst;
  }
}

TEST(StyleSourceAnnotations, CascadePriorityImportantInlineOutranksImportantSelector) {
  constexpr std::string_view source =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="8" height="8">
    <style>#target { fill: #0000ff !important; }</style>
    <rect id="target" width="8" height="8" style="fill: #00ff00 !important"/>
  </svg>)svg";
  auto document = ParseSvg(source);
  const auto annotations = ComputeStyleSourceAnnotations(document, source);
  const auto* inlineFill = FindContribution(
      annotations, StyleContributionKind::InlineStyleDeclaration, "fill", "fill: #00ff00", source);
  const auto* stylesheetFill = FindContribution(
      annotations, StyleContributionKind::StylesheetDeclaration, "fill", "fill: #0000ff", source);
  ASSERT_NE(inlineFill, nullptr);
  ASSERT_NE(stylesheetFill, nullptr);
  EXPECT_TRUE(inlineFill->effective);
  EXPECT_FALSE(stylesheetFill->effective);
}

TEST(StyleSourceAnnotations, StylesheetRuleReportsSelectorMatchedElementChipCount) {
  constexpr std::string_view kSource = R"svg(<svg xmlns="http://www.w3.org/2000/svg">
  <style>.hit { fill: red; }</style>
  <rect class="hit"/>
  <circle class="hit"/>
  <path/>
</svg>)svg";
  svg::SVGDocument document = ParseSvg(kSource);

  const StyleSourceAnnotations annotations = ComputeStyleSourceAnnotations(document, kSource);

  const StyleSourceContribution* fill = FindContribution(
      annotations, StyleContributionKind::StylesheetDeclaration, "fill", "fill: red", kSource);
  ASSERT_NE(fill, nullptr);
  EXPECT_TRUE(fill->showChip);
  EXPECT_EQ(fill->matchedElementCount, 2);
  EXPECT_TRUE(fill->effective);
}

TEST(StyleSourceAnnotations, EmptySourceReturnsNoAnnotations) {
  constexpr std::string_view kSource = R"svg(<svg xmlns="http://www.w3.org/2000/svg">
  <style>.hit { fill: red; }</style>
  <rect class="hit"/>
</svg>)svg";
  svg::SVGDocument document = ParseSvg(kSource);

  const StyleSourceAnnotations annotations = ComputeStyleSourceAnnotations(document, "");

  EXPECT_TRUE(annotations.contributions.empty());
}

TEST(StyleSourceAnnotations, ComputeAllowsConcurrentDom) {
  constexpr std::string_view kSource = R"svg(<svg xmlns="http://www.w3.org/2000/svg">
  <style>.hit { fill: red; }</style>
  <rect class="hit"/>
</svg>)svg";
  svg::SVGDocument document = ParseSvg(kSource);
  document.setThreadingMode(svg::ThreadingMode::ConcurrentDom);

  const StyleSourceAnnotations annotations = ComputeStyleSourceAnnotations(document, kSource);

  const StyleSourceContribution* fill = FindContribution(
      annotations, StyleContributionKind::StylesheetDeclaration, "fill", "fill: red", kSource);
  ASSERT_NE(fill, nullptr);
  EXPECT_EQ(fill->matchedElementCount, 1);
}

TEST(StyleSourceAnnotations, DetachedComputationReturnsResolvableElementTargets) {
  constexpr std::string_view kSource = R"svg(<svg xmlns="http://www.w3.org/2000/svg">
  <style>.hit { fill: red; }</style>
  <rect id="target" class="hit"/>
</svg>)svg";

  DetachedStyleSourceAnnotations detached =
      ComputeDetachedStyleSourceAnnotations(std::string(kSource));

  ASSERT_TRUE(detached.valid);
  const auto contributionIter = std::find_if(
      detached.contributions.begin(), detached.contributions.end(),
      [](const DetachedStyleSourceContribution& contribution) {
        return contribution.contribution.kind == StyleContributionKind::StylesheetDeclaration &&
               contribution.contribution.propertyName == "fill";
      });
  ASSERT_NE(contributionIter, detached.contributions.end());
  EXPECT_TRUE(contributionIter->contribution.matchedElements.empty());
  ASSERT_EQ(contributionIter->matchedElementTargetIndices.size(), 1u);
  ASSERT_EQ(detached.elementTargets.size(), 1u);

  svg::SVGDocument liveDocument = ParseSvg(kSource);
  const std::optional<svg::SVGElement> resolved =
      resolveAttributeWritebackTarget(liveDocument, detached.elementTargets.front());
  ASSERT_TRUE(resolved.has_value());
  EXPECT_EQ(resolved->getAttribute("id"), "target");
}

TEST(StyleSourceAnnotations, StylesheetChipAnchorsToSelectorRange) {
  constexpr std::string_view kSource = R"svg(<svg xmlns="http://www.w3.org/2000/svg">
  <style>
    .hit {
      fill: red;
      stroke: blue;
    }
  </style>
  <rect class="hit"/>
</svg>)svg";
  svg::SVGDocument document = ParseSvg(kSource);

  const StyleSourceAnnotations annotations = ComputeStyleSourceAnnotations(document, kSource);

  const StyleSourceContribution* fill = FindContribution(
      annotations, StyleContributionKind::StylesheetDeclaration, "fill", "fill: red", kSource);
  ASSERT_NE(fill, nullptr);
  EXPECT_TRUE(fill->showChip);
  EXPECT_EQ(SourceForRange(kSource, fill->chipRange), ".hit");

  const StyleSourceContribution* stroke = FindContribution(
      annotations, StyleContributionKind::StylesheetDeclaration, "stroke", "stroke: blue", kSource);
  ASSERT_NE(stroke, nullptr);
  EXPECT_FALSE(stroke->showChip);
  EXPECT_EQ(SourceForRange(kSource, stroke->chipRange), ".hit");
}

TEST(StyleSourceAnnotations, OverriddenStylesheetDeclarationKeepsOverrideTooltip) {
  constexpr std::string_view kSource = R"svg(<svg xmlns="http://www.w3.org/2000/svg">
  <style>
    .hit { fill: url(#paint); }
    .hit { fill: red; }
  </style>
  <rect class="hit"/>
</svg>)svg";
  svg::SVGDocument document = ParseSvg(kSource);

  const StyleSourceAnnotations annotations = ComputeStyleSourceAnnotations(document, kSource);

  const StyleSourceContribution* fillUrl =
      FindContribution(annotations, StyleContributionKind::StylesheetDeclaration, "fill",
                       "fill: url(#paint)", kSource);
  ASSERT_NE(fillUrl, nullptr);
  EXPECT_FALSE(fillUrl->effective);
  EXPECT_EQ(fillUrl->matchedElementCount, 1);
  EXPECT_EQ(fillUrl->chipTooltip, "Selector matches 1 element");
  EXPECT_EQ(fillUrl->tooltip,
            "fill is overridden by a later or higher-specificity CSS declaration");
}

TEST(StyleSourceAnnotations, StylesheetChipMarksOverflowWhenSelectorMatchesTooManyElements) {
  constexpr std::string_view kSource = R"svg(<svg xmlns="http://www.w3.org/2000/svg">
  <style>* { stroke-width: 0; }</style>
  <rect/>
  <rect/>
  <rect/>
  <rect/>
  <rect/>
  <rect/>
</svg>)svg";
  svg::SVGDocument document = ParseSvg(kSource);

  const StyleSourceAnnotations annotations = ComputeStyleSourceAnnotations(document, kSource);

  const StyleSourceContribution* strokeWidth =
      FindContribution(annotations, StyleContributionKind::StylesheetDeclaration, "stroke-width",
                       "stroke-width: 0", kSource);
  ASSERT_NE(strokeWidth, nullptr);
  EXPECT_TRUE(strokeWidth->showChip);
  EXPECT_GT(strokeWidth->matchedElementCount, 5);
  EXPECT_TRUE(strokeWidth->showOverflowMarker);
  EXPECT_EQ(strokeWidth->overflowTooltip, "Too many reverse refs to draw lines");
}

TEST(StyleSourceAnnotations, ReferenceResourceElementsShowReferenceCountAndUnusedStrike) {
  constexpr std::string_view kSource = R"svg(<svg xmlns="http://www.w3.org/2000/svg">
  <style>.hit { fill: url(#paint); }</style>
  <defs>
    <linearGradient id="paint"><stop offset="1"/></linearGradient>
    <linearGradient id="unused"><stop offset="1"/></linearGradient>
    <path id="shape"/>
  </defs>
  <use href="#shape"/>
  <rect class="hit"/>
</svg>)svg";
  svg::SVGDocument document = ParseSvg(kSource);

  const StyleSourceAnnotations annotations = ComputeStyleSourceAnnotations(document, kSource);

  const StyleSourceContribution* paint =
      FindContribution(annotations, StyleContributionKind::ReferenceResourceElement,
                       "linearGradient", R"(id="paint")", kSource);
  ASSERT_NE(paint, nullptr);
  EXPECT_TRUE(paint->showChip);
  EXPECT_TRUE(paint->effective);
  EXPECT_EQ(paint->matchedElementCount, 1);
  EXPECT_EQ(paint->chipTooltip, "Referenced 1 time");
  EXPECT_EQ(SourceForRange(kSource, paint->chipRange), R"(<linearGradient id="paint">)");

  const StyleSourceContribution* unused =
      FindContribution(annotations, StyleContributionKind::ReferenceResourceElement,
                       "linearGradient", R"(id="unused")", kSource);
  ASSERT_NE(unused, nullptr);
  EXPECT_TRUE(unused->showChip);
  EXPECT_FALSE(unused->effective);
  EXPECT_EQ(unused->matchedElementCount, 0);
  EXPECT_EQ(unused->tooltip, "linearGradient #unused is not referenced");
  EXPECT_EQ(unused->chipTooltip, "Referenced 0 times");

  const StyleSourceContribution* shape =
      FindContribution(annotations, StyleContributionKind::ReferenceResourceElement, "path",
                       R"(id="shape")", kSource);
  ASSERT_NE(shape, nullptr);
  EXPECT_TRUE(shape->effective);
  EXPECT_EQ(shape->matchedElementCount, 1);
}

TEST(StyleSourceAnnotations, ReferenceResourceElementMarksOverflowWhenTooManyReverseRefs) {
  constexpr std::string_view kSource = R"svg(<svg xmlns="http://www.w3.org/2000/svg">
  <defs><linearGradient id="paint"><stop offset="1"/></linearGradient></defs>
  <rect fill="url(#paint)"/>
  <rect fill="url(#paint)"/>
  <rect fill="url(#paint)"/>
  <rect fill="url(#paint)"/>
  <rect fill="url(#paint)"/>
  <rect fill="url(#paint)"/>
</svg>)svg";
  svg::SVGDocument document = ParseSvg(kSource);

  const StyleSourceAnnotations annotations = ComputeStyleSourceAnnotations(document, kSource);

  const StyleSourceContribution* paint =
      FindContribution(annotations, StyleContributionKind::ReferenceResourceElement,
                       "linearGradient", R"(id="paint")", kSource);
  ASSERT_NE(paint, nullptr);
  EXPECT_TRUE(paint->showChip);
  EXPECT_EQ(paint->matchedElementCount, 6);
  EXPECT_TRUE(paint->showOverflowMarker);
  EXPECT_EQ(paint->overflowTooltip, "Too many reverse refs to draw lines");
}

TEST(StyleSourceAnnotations, ReferenceResourceClassificationSkipsNonResourceDefinitionNodes) {
  constexpr std::string_view kSource = R"svg(<svg xmlns="http://www.w3.org/2000/svg">
  <defs id="defs">
    <style id="style">rect { fill: url('#symbol'); }</style>
    <symbol id="symbol"><rect/></symbol>
    <linearGradient id="paint"><stop id="stop" offset="1"/></linearGradient>
  </defs>
  <use href="#symbol"/>
  <rect fill="url(#paint)"/>
</svg>)svg";
  svg::SVGDocument document = ParseSvg(kSource);

  const StyleSourceAnnotations annotations = ComputeStyleSourceAnnotations(document, kSource);

  EXPECT_EQ(FindContribution(annotations, StyleContributionKind::ReferenceResourceElement, "defs",
                             R"(id="defs")", kSource),
            nullptr);
  EXPECT_EQ(FindContribution(annotations, StyleContributionKind::ReferenceResourceElement, "style",
                             R"(id="style")", kSource),
            nullptr);
  EXPECT_EQ(FindContribution(annotations, StyleContributionKind::ReferenceResourceElement, "stop",
                             R"(id="stop")", kSource),
            nullptr);

  const StyleSourceContribution* symbol =
      FindContribution(annotations, StyleContributionKind::ReferenceResourceElement, "symbol",
                       R"(id="symbol")", kSource);
  ASSERT_NE(symbol, nullptr);
  EXPECT_TRUE(symbol->effective);
  EXPECT_EQ(symbol->matchedElementCount, 2);
}

TEST(StyleSourceAnnotations, ReferenceResourceKindsAreAnnotated) {
  constexpr std::string_view kSource = R"svg(<svg xmlns="http://www.w3.org/2000/svg">
  <defs>
    <clipPath id="clip"><rect/></clipPath>
    <filter id="blur"><feGaussianBlur/></filter>
    <marker id="arrow"><path d="M0 0L5 5"/></marker>
    <mask id="mask"><rect/></mask>
    <pattern id="pattern"><rect/></pattern>
    <radialGradient id="radial"><stop offset="1"/></radialGradient>
    <path id="shape"/>
  </defs>
  <g clip-path="url(#clip)" filter="url(#blur)" marker-end="url(#arrow)"
     mask="url(#mask)" fill="url(#pattern)" stroke="url(#radial)">
    <use href="#shape"/>
  </g>
</svg>)svg";
  svg::SVGDocument document = ParseSvg(kSource);

  const StyleSourceAnnotations annotations = ComputeStyleSourceAnnotations(document, kSource);

  for (const auto [tagName, idNeedle] : {
           std::pair<std::string_view, std::string_view>{"clipPath", R"(id="clip")"},
           std::pair<std::string_view, std::string_view>{"filter", R"(id="blur")"},
           std::pair<std::string_view, std::string_view>{"marker", R"(id="arrow")"},
           std::pair<std::string_view, std::string_view>{"mask", R"(id="mask")"},
           std::pair<std::string_view, std::string_view>{"pattern", R"(id="pattern")"},
           std::pair<std::string_view, std::string_view>{"radialGradient", R"(id="radial")"},
           std::pair<std::string_view, std::string_view>{"path", R"(id="shape")"},
       }) {
    const StyleSourceContribution* contribution = FindContribution(
        annotations, StyleContributionKind::ReferenceResourceElement, tagName, idNeedle, kSource);
    ASSERT_NE(contribution, nullptr) << tagName;
    EXPECT_TRUE(contribution->effective) << tagName;
    EXPECT_EQ(contribution->matchedElementCount, 1) << tagName;
  }
}

TEST(StyleSourceAnnotations, EmptyFragmentReferencesDoNotIncrementResourceCounts) {
  constexpr std::string_view kSource = R"svg(<svg xmlns="http://www.w3.org/2000/svg">
  <defs><path id="shape"/></defs>
  <use href="#"/>
  <rect fill="url(#)"/>
</svg>)svg";
  svg::SVGDocument document = ParseSvg(kSource);

  const StyleSourceAnnotations annotations = ComputeStyleSourceAnnotations(document, kSource);

  const StyleSourceContribution* shape =
      FindContribution(annotations, StyleContributionKind::ReferenceResourceElement, "path",
                       R"(id="shape")", kSource);
  ASSERT_NE(shape, nullptr);
  EXPECT_FALSE(shape->effective);
  EXPECT_EQ(shape->matchedElementCount, 0);
}

TEST(StyleSourceAnnotations, ResourceCountsFollowTheDecodedId) {
  constexpr std::string_view kSource = R"svg(<svg xmlns="http://www.w3.org/2000/svg">
  <style>
    .spaced { fill: url(#a%20b); stroke: URL("#a%2520b"); }
    .escaped { fill: url(#a\ b); stroke: url(other.svg#a%20b); }
  </style>
  <defs>
    <linearGradient id="a b"/>
    <linearGradient id="a%20b" href=" #a%20b "/>
  </defs>
  <rect class="spaced" fill="url(#a%20b)"/>
  <rect class="escaped" style="stroke: url(' #a%2520b ')"/>
</svg>)svg";
  svg::SVGDocument document = ParseSvg(kSource);

  const StyleSourceAnnotations annotations = ComputeStyleSourceAnnotations(document, kSource);

  const StyleSourceContribution* spaced =
      FindContribution(annotations, StyleContributionKind::ReferenceResourceElement,
                       "linearGradient", R"(id="a b")", kSource);
  ASSERT_THAT(spaced, testing::NotNull());
  EXPECT_THAT(spaced->chipTooltip, testing::Eq("Referenced 4 times"));
  const StyleSourceContribution* literal =
      FindContribution(annotations, StyleContributionKind::ReferenceResourceElement,
                       "linearGradient", R"(id="a%20b")", kSource);
  ASSERT_THAT(literal, testing::NotNull());
  EXPECT_THAT(literal->chipTooltip, testing::Eq("Referenced 2 times"));
}

TEST(StyleSourceAnnotations, ResourceCountsIncludeAnimatedHrefValues) {
  constexpr std::string_view kSource = R"svg(<svg xmlns="http://www.w3.org/2000/svg">
  <defs><g id="b"/></defs>
  <use>
    <animate attributeName="href" values="#a;#b"/>
    <set attributeName="href" to="#b"/>
    <animate attributeName="fill" values="#b;#c"/>
  </use>
</svg>)svg";
  svg::SVGDocument document = ParseSvg(kSource);

  const StyleSourceAnnotations annotations = ComputeStyleSourceAnnotations(document, kSource);

  const StyleSourceContribution* drawing = FindContribution(
      annotations, StyleContributionKind::ReferenceResourceElement, "g", R"(id="b")", kSource);
  ASSERT_THAT(drawing, testing::NotNull());
  EXPECT_THAT(drawing->chipTooltip, testing::Eq("Referenced 2 times"));
}

TEST(StyleSourceAnnotations, AnAnimatedHrefTrackCountsEachElementOnce) {
  constexpr std::string_view kSource = R"svg(<svg xmlns="http://www.w3.org/2000/svg">
  <defs><g id="b"/></defs>
  <use><animate attributeName="href" values="#b;#a;#b;#b;#%62;#b;#b"/></use>
</svg>)svg";
  svg::SVGDocument document = ParseSvg(kSource);

  const StyleSourceAnnotations annotations = ComputeStyleSourceAnnotations(document, kSource);

  const StyleSourceContribution* drawing = FindContribution(
      annotations, StyleContributionKind::ReferenceResourceElement, "g", R"(id="b")", kSource);
  ASSERT_THAT(drawing, testing::NotNull());
  EXPECT_THAT(drawing->chipTooltip, testing::Eq("Referenced 1 time"));
  EXPECT_THAT(drawing->overflowTooltip, testing::IsEmpty());
  EXPECT_THAT(drawing->matchedElements, testing::SizeIs(1));
}

TEST(StyleSourceAnnotations, CssUrlReferencesHandleSingleQuotesAndUnquotedWhitespace) {
  constexpr std::string_view kSource = R"svg(<svg xmlns="http://www.w3.org/2000/svg">
  <style>
    .quoted { fill: url( '#paint' ); stroke: url(#stroke ); }
    .external { filter: url(http://example.invalid/filter); }
  </style>
  <defs>
    <linearGradient id="paint"><stop offset="1"/></linearGradient>
    <linearGradient id="stroke"><stop offset="1"/></linearGradient>
  </defs>
  <rect class="quoted external"/>
</svg>)svg";
  svg::SVGDocument document = ParseSvg(kSource);

  const StyleSourceAnnotations annotations = ComputeStyleSourceAnnotations(document, kSource);

  const StyleSourceContribution* paint =
      FindContribution(annotations, StyleContributionKind::ReferenceResourceElement,
                       "linearGradient", R"(id="paint")", kSource);
  ASSERT_NE(paint, nullptr);
  EXPECT_TRUE(paint->effective);
  EXPECT_EQ(paint->matchedElementCount, 1);

  const StyleSourceContribution* stroke =
      FindContribution(annotations, StyleContributionKind::ReferenceResourceElement,
                       "linearGradient", R"(id="stroke")", kSource);
  ASSERT_NE(stroke, nullptr);
  EXPECT_TRUE(stroke->effective);
  EXPECT_EQ(stroke->matchedElementCount, 1);
}

TEST(StyleSourceAnnotations, InlineStyleDeclarationDoesNotShowSelectorChip) {
  constexpr std::string_view kSource = R"svg(<svg xmlns="http://www.w3.org/2000/svg">
  <rect style="fill: red; stroke: blue"/>
</svg>)svg";
  svg::SVGDocument document = ParseSvg(kSource);

  const StyleSourceAnnotations annotations = ComputeStyleSourceAnnotations(document, kSource);

  const StyleSourceContribution* fill = FindContribution(
      annotations, StyleContributionKind::InlineStyleDeclaration, "fill", "fill: red", kSource);
  ASSERT_NE(fill, nullptr);
  EXPECT_FALSE(fill->showChip);
  EXPECT_EQ(fill->matchedElementCount, 1);
  EXPECT_TRUE(fill->effective);
}

TEST(StyleSourceAnnotations, PresentationAttributeDimsWhenOverriddenByInlineStyle) {
  constexpr std::string_view kSource = R"svg(<svg xmlns="http://www.w3.org/2000/svg">
  <rect fill="red" style="fill: blue"/>
</svg>)svg";
  svg::SVGDocument document = ParseSvg(kSource);

  const StyleSourceAnnotations annotations = ComputeStyleSourceAnnotations(document, kSource);

  const StyleSourceContribution* presentationFill = FindContribution(
      annotations, StyleContributionKind::PresentationAttribute, "fill", "fill=\"red\"", kSource);
  ASSERT_NE(presentationFill, nullptr);
  EXPECT_FALSE(presentationFill->showChip);
  EXPECT_FALSE(presentationFill->effective);

  const StyleSourceContribution* inlineFill = FindContribution(
      annotations, StyleContributionKind::InlineStyleDeclaration, "fill", "fill: blue", kSource);
  ASSERT_NE(inlineFill, nullptr);
  EXPECT_TRUE(inlineFill->effective);
}

TEST(StyleSourceAnnotations, PresentationStrokeWidthDimsWhenOverriddenByStylesheet) {
  constexpr std::string_view kSource = R"svg(<svg xmlns="http://www.w3.org/2000/svg">
  <style>.wide { stroke-width: 3; }</style>
  <rect class="wide" stroke-width="1"/>
</svg>)svg";
  svg::SVGDocument document = ParseSvg(kSource);

  const StyleSourceAnnotations annotations = ComputeStyleSourceAnnotations(document, kSource);

  const StyleSourceContribution* presentationStrokeWidth =
      FindContribution(annotations, StyleContributionKind::PresentationAttribute, "stroke-width",
                       "stroke-width=\"1\"", kSource);
  ASSERT_NE(presentationStrokeWidth, nullptr);
  EXPECT_FALSE(presentationStrokeWidth->effective);

  const StyleSourceContribution* stylesheetStrokeWidth =
      FindContribution(annotations, StyleContributionKind::StylesheetDeclaration, "stroke-width",
                       "stroke-width: 3", kSource);
  ASSERT_NE(stylesheetStrokeWidth, nullptr);
  EXPECT_TRUE(stylesheetStrokeWidth->showChip);
  EXPECT_EQ(stylesheetStrokeWidth->matchedElementCount, 1);
  EXPECT_TRUE(stylesheetStrokeWidth->effective);
}

TEST(StyleSourceAnnotations, PresentationAttributeStaysActiveWithoutOverride) {
  constexpr std::string_view kSource = R"svg(<svg xmlns="http://www.w3.org/2000/svg">
  <rect fill="red"/>
</svg>)svg";
  svg::SVGDocument document = ParseSvg(kSource);

  const StyleSourceAnnotations annotations = ComputeStyleSourceAnnotations(document, kSource);

  const StyleSourceContribution* presentationFill = FindContribution(
      annotations, StyleContributionKind::PresentationAttribute, "fill", "fill=\"red\"", kSource);
  ASSERT_NE(presentationFill, nullptr);
  EXPECT_TRUE(presentationFill->effective);
}

TEST(StyleSourceAnnotations, PresentationAttributeWithoutSourceLocationIsSkippedInCascade) {
  constexpr std::string_view kSource = R"svg(<svg xmlns="http://www.w3.org/2000/svg">
  <rect id="target" fill="red"/>
</svg>)svg";
  svg::SVGDocument document = ParseSvg(kSource);
  document.withWriteAccess([&document](svg::DocumentWriteAccess&) {
    std::optional<svg::SVGElement> target = document.querySelector("#target");
    ASSERT_TRUE(target.has_value());
    std::optional<xml::XMLNode> xmlNode = xml::XMLNode::TryCast(target->entityHandle());
    ASSERT_TRUE(xmlNode.has_value());
    xmlNode->clearAttributeSourceLocation("fill");
  });

  const StyleSourceAnnotations annotations = ComputeStyleSourceAnnotations(document, kSource);

  EXPECT_EQ(FindContribution(annotations, StyleContributionKind::PresentationAttribute, "fill",
                             "fill=\"red\"", kSource),
            nullptr);
}

TEST(StyleSourceAnnotations, StaleNonEmptySourceRangesAreSkipped) {
  constexpr std::string_view kSource = R"svg(<svg xmlns="http://www.w3.org/2000/svg">
  <style>.hit { fill: red; }</style>
  <defs><linearGradient id="paint"><stop offset="1"/></linearGradient></defs>
  <rect class="hit" fill="url(#paint)"/>
</svg>)svg";
  svg::SVGDocument document = ParseSvg(kSource);

  const StyleSourceAnnotations annotations = ComputeStyleSourceAnnotations(document, "<svg");

  EXPECT_TRUE(annotations.contributions.empty());
}

TEST(StyleSourceAnnotations, LaterInlineDeclarationWinsEqualSpecificityTie) {
  constexpr std::string_view kSource = R"svg(<svg xmlns="http://www.w3.org/2000/svg">
  <rect style="fill: red; fill: blue"/>
</svg>)svg";
  svg::SVGDocument document = ParseSvg(kSource);

  const StyleSourceAnnotations annotations = ComputeStyleSourceAnnotations(document, kSource);

  const StyleSourceContribution* red = FindContribution(
      annotations, StyleContributionKind::InlineStyleDeclaration, "fill", "fill: red", kSource);
  ASSERT_NE(red, nullptr);
  EXPECT_FALSE(red->effective);

  const StyleSourceContribution* blue = FindContribution(
      annotations, StyleContributionKind::InlineStyleDeclaration, "fill", "fill: blue", kSource);
  ASSERT_NE(blue, nullptr);
  EXPECT_TRUE(blue->effective);
}

TEST(StyleSourceAnnotations, StylesheetDeclarationStaysActiveIfItWinsForAnyMatchedElement) {
  constexpr std::string_view kSource = R"svg(<svg xmlns="http://www.w3.org/2000/svg">
  <style>.hit { fill: red; }</style>
  <rect class="hit" style="fill: blue"/>
  <circle class="hit"/>
</svg>)svg";
  svg::SVGDocument document = ParseSvg(kSource);

  const StyleSourceAnnotations annotations = ComputeStyleSourceAnnotations(document, kSource);

  const StyleSourceContribution* stylesheetFill = FindContribution(
      annotations, StyleContributionKind::StylesheetDeclaration, "fill", "fill: red", kSource);
  ASSERT_NE(stylesheetFill, nullptr);
  EXPECT_EQ(stylesheetFill->matchedElementCount, 2);
  EXPECT_TRUE(stylesheetFill->effective);
}

TEST(StyleSourceAnnotations, ImportantStylesheetDeclarationOverridesInlineStyle) {
  constexpr std::string_view kSource = R"svg(<svg xmlns="http://www.w3.org/2000/svg">
  <style>rect { fill: red !important; }</style>
  <rect style="fill: blue"/>
</svg>)svg";
  svg::SVGDocument document = ParseSvg(kSource);

  const StyleSourceAnnotations annotations = ComputeStyleSourceAnnotations(document, kSource);

  const StyleSourceContribution* stylesheetFill =
      FindContribution(annotations, StyleContributionKind::StylesheetDeclaration, "fill",
                       "fill: red !important", kSource);
  ASSERT_NE(stylesheetFill, nullptr);
  EXPECT_TRUE(stylesheetFill->effective);

  const StyleSourceContribution* inlineFill = FindContribution(
      annotations, StyleContributionKind::InlineStyleDeclaration, "fill", "fill: blue", kSource);
  ASSERT_NE(inlineFill, nullptr);
  EXPECT_FALSE(inlineFill->effective);
  EXPECT_EQ(inlineFill->tooltip, "fill is overridden by !important CSS");
}

TEST(StyleSourceAnnotations, InvalidLocalDeclarationsRemainIneffective) {
  constexpr std::string_view kSource = R"svg(<svg xmlns="http://www.w3.org/2000/svg">
  <rect fill="not-a-color" style="fill: also-not-a-color"/>
</svg>)svg";
  svg::SVGDocument document = ParseSvg(kSource);

  const StyleSourceAnnotations annotations = ComputeStyleSourceAnnotations(document, kSource);

  const StyleSourceContribution* presentationFill =
      FindContribution(annotations, StyleContributionKind::PresentationAttribute, "fill",
                       "fill=\"not-a-color\"", kSource);
  ASSERT_NE(presentationFill, nullptr);
  EXPECT_FALSE(presentationFill->effective);

  const StyleSourceContribution* inlineFill =
      FindContribution(annotations, StyleContributionKind::InlineStyleDeclaration, "fill",
                       "fill: also-not-a-color", kSource);
  ASSERT_NE(inlineFill, nullptr);
  EXPECT_FALSE(inlineFill->effective);
}

TEST(StyleSourceAnnotations, LooseUrlAndHrefReferencesContributeResourceCounts) {
  constexpr std::string_view kSource =
      R"svg(<svg xmlns="http://www.w3.org/2000/svg">
  <style>.quoted { fill: url( "#paint" ); stroke: url( http://example.invalid/paint ); }</style>
  <defs>
    <linearGradient id="base"><stop offset="0"/></linearGradient>
    <linearGradient id="paint" href=" #base "><stop offset="1"/></linearGradient>
    <path id="shape"/>
  </defs>
  <rect class="quoted"/>
  <use href=" #shape "/>
  <use href=" not-a-fragment "/>
</svg>)svg";
  svg::SVGDocument document = ParseSvg(kSource);

  const StyleSourceAnnotations annotations = ComputeStyleSourceAnnotations(document, kSource);

  const StyleSourceContribution* paint =
      FindContribution(annotations, StyleContributionKind::ReferenceResourceElement,
                       "linearGradient", R"(id="paint")", kSource);
  ASSERT_NE(paint, nullptr);
  EXPECT_TRUE(paint->effective);
  EXPECT_EQ(paint->matchedElementCount, 1);
  EXPECT_EQ(paint->chipTooltip, "Referenced 1 time");

  const StyleSourceContribution* base =
      FindContribution(annotations, StyleContributionKind::ReferenceResourceElement,
                       "linearGradient", R"(id="base")", kSource);
  ASSERT_NE(base, nullptr);
  EXPECT_TRUE(base->effective);
  EXPECT_EQ(base->matchedElementCount, 1);

  const StyleSourceContribution* shape =
      FindContribution(annotations, StyleContributionKind::ReferenceResourceElement, "path",
                       R"(id="shape")", kSource);
  ASSERT_NE(shape, nullptr);
  EXPECT_TRUE(shape->effective);
  EXPECT_EQ(shape->matchedElementCount, 1);
}

TEST(StyleSourceAnnotations, OverflowContributionsDoNotRetainUnboundedMatchedElements) {
  std::string source =
      "<svg xmlns=\"http://www.w3.org/2000/svg\">\n"
      "  <style>.hit { fill: url(#paint); stroke: blue; }</style>\n"
      "  <defs><linearGradient id=\"paint\"><stop offset=\"1\"/></linearGradient></defs>\n";
  for (int i = 0; i < 20; ++i) {
    source += "  <rect id=\"r" + std::to_string(i) + "\" class=\"hit\" fill=\"url(#paint)\"/>\n";
  }
  source += "</svg>";

  svg::SVGDocument document = ParseSvg(source);
  const StyleSourceAnnotations annotations = ComputeStyleSourceAnnotations(document, source);

  const StyleSourceContribution* fill =
      FindContribution(annotations, StyleContributionKind::StylesheetDeclaration, "fill",
                       "fill: url(#paint)", source);
  ASSERT_NE(fill, nullptr);
  EXPECT_TRUE(fill->showChip);
  EXPECT_EQ(fill->matchedElementCount, 20);
  EXPECT_TRUE(fill->showOverflowMarker);
  EXPECT_THAT(fill->matchedElements, testing::SizeIs(testing::Le(5u)));

  const StyleSourceContribution* paint =
      FindContribution(annotations, StyleContributionKind::ReferenceResourceElement,
                       "linearGradient", R"(id="paint")", source);
  ASSERT_NE(paint, nullptr);
  EXPECT_TRUE(paint->showChip);
  EXPECT_GE(paint->matchedElementCount, 20);
  EXPECT_TRUE(paint->showOverflowMarker);
  EXPECT_THAT(paint->matchedElements, testing::SizeIs(testing::Le(5u)));

  const DetachedStyleSourceAnnotations detached = ComputeDetachedStyleSourceAnnotations(source);
  ASSERT_TRUE(detached.valid);
  for (const DetachedStyleSourceContribution& item : detached.contributions) {
    EXPECT_THAT(item.matchedElementTargetIndices, testing::SizeIs(testing::Le(5u)));
  }
}

TEST(StyleSourceAnnotations, BoundsAggregateFanoutForPathologicalStylesheet) {
  std::string source = "<svg xmlns=\"http://www.w3.org/2000/svg\">\n  <style>\n";
  for (int r = 0; r < 200; ++r) {
    source +=
        "    .hit { fill: red; stroke: blue; opacity: 0.5; stroke-width: 2; "
        "fill-opacity: 0.8; }\n";
  }
  source += "  </style>\n";
  for (int e = 0; e < 200; ++e) {
    source += "  <rect id=\"r" + std::to_string(e) + "\" class=\"hit\"/>\n";
  }
  source += "</svg>";

  svg::SVGDocument document = ParseSvg(source);
  const StyleSourceAnnotations annotations = ComputeStyleSourceAnnotations(document, source);

  EXPECT_TRUE(annotations.truncated);
  EXPECT_THAT(annotations.contributions, testing::IsEmpty());

  const DetachedStyleSourceAnnotations detached = ComputeDetachedStyleSourceAnnotations(source);
  ASSERT_TRUE(detached.valid);
  EXPECT_TRUE(detached.truncated);
  EXPECT_THAT(detached.contributions, testing::IsEmpty());
  EXPECT_THAT(detached.elementTargets, testing::IsEmpty());
}

TEST(StyleSourceAnnotations, BoundsAggregateFanoutForEmptyStylesheetRules) {
  std::string source = "<svg xmlns=\"http://www.w3.org/2000/svg\">\n  <style>\n";
  for (int r = 0; r < 400; ++r) {
    source += "    .hit {}\n";
  }
  source += "  </style>\n";
  for (int e = 0; e < 200; ++e) {
    source += "  <rect id=\"r" + std::to_string(e) + "\" class=\"hit\"/>\n";
  }
  source += "</svg>";

  svg::SVGDocument document = ParseSvg(source);
  const StyleSourceAnnotations annotations = ComputeStyleSourceAnnotations(document, source);
  EXPECT_TRUE(annotations.truncated);
  EXPECT_THAT(annotations.contributions, testing::IsEmpty());
}

TEST(StyleSourceAnnotations, ElementLimitTruncationSuppressesUnverifiedContributions) {
  std::string source =
      "<svg xmlns=\"http://www.w3.org/2000/svg\">\n"
      "  <style>.hit { fill: red; }</style>\n";
  for (std::size_t i = 0; i < kMaximumStyleSourceElements + 1u; ++i) {
    source += "  <rect class=\"hit\"/>\n";
  }
  source += "</svg>";

  svg::SVGDocument document = ParseSvg(source);
  const StyleSourceAnnotations annotations = ComputeStyleSourceAnnotations(document, source);
  EXPECT_TRUE(annotations.truncated);
  EXPECT_THAT(annotations.contributions, testing::IsEmpty());
}

}  // namespace
}  // namespace donner::editor
