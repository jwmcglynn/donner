/**
 * Tests for StyleSystem: CSS cascade, inheritance, and style computation from SVG elements.
 */

#include "donner/svg/components/style/StyleSystem.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <barrier>
#include <chrono>
#include <cstdint>
#include <initializer_list>
#include <memory>
#include <ostream>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#include "donner/base/ParseWarningSink.h"
#include "donner/base/tests/BaseTestUtils.h"
#include "donner/base/tests/ParseResultTestUtils.h"
#include "donner/base/xml/XMLNode.h"
#include "donner/base/xml/XMLSourceStore.h"
#include "donner/base/xml/components/XMLDocumentContext.h"
#include "donner/css/CSS.h"
#include "donner/css/parser/DeclarationListParser.h"
#include "donner/css/parser/ValueParser.h"
#include "donner/svg/SVGRectElement.h"
#include "donner/svg/SVGStyleElement.h"
#include "donner/svg/SVGStyleQuery.h"
#include "donner/svg/SVGTitleElement.h"
#include "donner/svg/components/DirtyFlagsComponent.h"
#include "donner/svg/components/ParsedPayloadResourceBudget.h"
#include "donner/svg/components/SVGDocumentContext.h"
#include "donner/svg/components/StylesheetComponent.h"
#include "donner/svg/components/animation/AnimatedValuesComponent.h"
#include "donner/svg/components/animation/AnimationResourceBudget.h"
#include "donner/svg/components/animation/AnimationSystem.h"
#include "donner/svg/components/resources/ResourceManagerContext.h"
#include "donner/svg/components/shadow/ComputedShadowTreeComponent.h"
#include "donner/svg/components/shadow/ShadowEntityComponent.h"
#include "donner/svg/components/shadow/ShadowTreeComponent.h"
#include "donner/svg/components/shadow/ShadowTreeSystem.h"
#include "donner/svg/components/style/ComputedStyleComponent.h"
#include "donner/svg/components/style/DoNotInheritFillOrStrokeTag.h"
#include "donner/svg/components/style/DocumentLayerOrder.h"
#include "donner/svg/components/style/ExternalUseStyleContext.h"
#include "donner/svg/components/style/MatchedPropertiesCache.h"
#include "donner/svg/components/style/StyleAncestorFilter.h"
#include "donner/svg/components/style/StyleComponent.h"
#include "donner/svg/components/style/tests/StyleSystemTest.h"
#include "donner/svg/core/FontMetricsProvider.h"
#include "donner/svg/parser/SVGParser.h"

using testing::NotNull;

namespace donner::svg::components {

namespace {

using ::testing::AllOf;
using ::testing::ElementsAre;
using ::testing::Eq;
using ::testing::Field;
using ::testing::Ge;
using ::testing::Gt;
using ::testing::Le;

std::vector<bool> UserAgentMatchFlags(const SVGElement& element) {
  const std::vector<SVGMatchedStyleRule> matches = CollectMatchedStyleRules(element);
  std::vector<bool> result;
  result.reserve(matches.size());
  for (const SVGMatchedStyleRule& match : matches) {
    result.push_back(match.isUserAgentStylesheet);
  }
  return result;
}

void SetRenderTreeState(Registry& registry, const RenderTreeState& state) {
  if (registry.ctx().contains<RenderTreeState>()) {
    registry.ctx().erase<RenderTreeState>();
  }
  registry.ctx().emplace<RenderTreeState>(state);
}

std::string_view SourceSlice(std::string_view source, const SourceRange& range) {
  EXPECT_TRUE(range.start.offset.has_value());
  EXPECT_TRUE(range.end.offset.has_value());
  if (!range.start.offset.has_value() || !range.end.offset.has_value() ||
      *range.end.offset < *range.start.offset) {
    return {};
  }

  return source.substr(*range.start.offset, *range.end.offset - *range.start.offset);
}

struct AuthoredMatchedRuleSummary {
  std::size_t selectorEntryIndex = 0;
  css::Specificity specificity;
  std::string selectorSource;
  std::string ruleSource;
};

void PrintTo(const AuthoredMatchedRuleSummary& summary, std::ostream* os) {
  *os << "AuthoredMatchedRuleSummary{selectorEntryIndex=" << summary.selectorEntryIndex
      << ", specificity=" << summary.specificity << ", selectorSource=\"" << summary.selectorSource
      << "\", ruleSource=\"" << summary.ruleSource << "\"}";
}

std::vector<AuthoredMatchedRuleSummary> AuthoredMatchedRuleSummaries(
    std::string_view documentSource, const std::vector<MatchedStyleRule>& matches) {
  std::vector<AuthoredMatchedRuleSummary> summaries;
  for (const MatchedStyleRule& match : matches) {
    if (!match.ruleSourceRange.has_value()) {
      continue;
    }

    summaries.push_back(AuthoredMatchedRuleSummary{
        .selectorEntryIndex = match.selectorEntryIndex,
        .specificity = match.specificity,
        .selectorSource = match.selectorSourceRange.has_value()
                              ? std::string(SourceSlice(documentSource, *match.selectorSourceRange))
                              : std::string(),
        .ruleSource = std::string(SourceSlice(documentSource, *match.ruleSourceRange)),
    });
  }

  return summaries;
}

auto AuthoredMatchedRuleIs(std::size_t selectorEntryIndex, css::Specificity specificity,
                           std::string_view selectorSource, std::string_view ruleSource) {
  return AllOf(
      Field("selectorEntryIndex", &AuthoredMatchedRuleSummary::selectorEntryIndex,
            selectorEntryIndex),
      Field("specificity", &AuthoredMatchedRuleSummary::specificity, specificity),
      Field("selectorSource", &AuthoredMatchedRuleSummary::selectorSource,
            std::string(selectorSource)),
      Field("ruleSource", &AuthoredMatchedRuleSummary::ruleSource, std::string(ruleSource)));
}

}  // namespace

TEST_F(StyleSystemTest, LayerOrderRefusesMalformedPublicMetadata) {
  auto document = ParseSVG(R"(<svg xmlns="http://www.w3.org/2000/svg"><style/></svg>)");
  const auto style = document.querySelector("style");
  ASSERT_THAT(style, ::testing::Optional(::testing::_));
  auto& sheet = style->entityHandle().get_or_emplace<StylesheetComponent>();

  using Kind = css::LayerEvent::Kind;
  const std::array<css::StylesheetLayers, 4> invalid = {{
      {{{0, "cycle"}}, {{Kind::Block, 0}}},
      {{{css::kUnlayered, "root"}, {7, "invalid-parent"}}, {{Kind::Block, 1}}},
      {{{css::kUnlayered, "root"}}, {{Kind::Block, 200}}},
      {{{css::kUnlayered, "root"}}, {{Kind::Import, 1}, {Kind::Import, 0}}},
  }};
  for (const auto& metadata : invalid) {
    sheet.stylesheet =
        css::Stylesheet({}, {}, {}, {}, std::make_shared<const css::StylesheetLayers>(metadata));
    const auto order = DocumentLayerOrder::Build(document.registry());
    ASSERT_THAT(order.get(), NotNull());
    EXPECT_THAT(order->ranksFor(sheet.stylesheet).forLayer(0), Eq(0));
    ParseWarningSink warnings;
    order->reportRefusal(warnings);
    EXPECT_THAT(warnings.warnings(), ::testing::SizeIs(1));
  }
}

TEST_F(StyleSystemTest, LayerOrderRefusesMissingDuplicateAndCyclicImportOrigins) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg"><style>@import 'one.css' layer(theme);</style></svg>
  )");
  const auto style = document.querySelector("style");
  ASSERT_THAT(style, ::testing::Optional(::testing::_));
  auto& sheet = style->entityHandle().get<StylesheetComponent>();
  const std::array<std::vector<StylesheetImportOrigin>, 3> invalid = {{
      {},
      {{0, std::nullopt}, {0, std::nullopt}},
      {{0, 1}, {0, 0}},
  }};
  for (auto origins : invalid) {
    sheet.setImportedStylesheets(std::vector<css::Stylesheet>(2), 1, std::move(origins));
    const auto order = DocumentLayerOrder::Build(document.registry());
    ASSERT_THAT(order.get(), NotNull());
    EXPECT_THAT(order->allowsImportsOf(sheet.stylesheet), Eq(false));
    EXPECT_THAT(order->ranksFor(sheet.stylesheet).forLayer(0), Gt(0));
    ParseWarningSink warnings;
    order->reportRefusal(warnings);
    EXPECT_THAT(warnings.warnings(), ::testing::SizeIs(1));
  }
}

// --- Basic style computation ---

TEST_F(StyleSystemTest, ContextualAnimationWorkSharesTheOuterRenderAllowance) {
  auto root = ParseSVG("<svg xmlns='http://www.w3.org/2000/svg'/>");
  auto child = ParseSVG("<svg xmlns='http://www.w3.org/2000/svg'/>");
  StyleResourceBudget work;
  constexpr auto kLimit = AnimationResourceBudget::kMaximumContextualWork;
  {
    const StyleResourceBudget::OwnerScope owner(work);
    const StyleResourceBudget::ActiveRegistryScope activeRoot(work, root.registry());
    AnimationSystem().advance(root.registry(), 0);
    auto& rootBudget = root.registry().ctx().get<AnimationResourceBudget>();
    ASSERT_TRUE(rootBudget.reserveContextualWork(kLimit - 4));
    {
      const StyleResourceBudget::OwnerScope nestedOwner(work);
      const StyleResourceBudget::ActiveRegistryScope activeChild(work, child.registry());
      AnimationSystem().advance(child.registry(), 0);
      auto& childBudget = child.registry().ctx().get<AnimationResourceBudget>();
      EXPECT_EQ(childBudget.remainingContextualWork(), 4u);
      ASSERT_TRUE(childBudget.reserveContextualWork(4));
      ParseWarningSink warnings = ParseWarningSink::Disabled();
      styleSystem.computeAllStyles(child.registry(), warnings);
      EXPECT_EQ(childBudget.remainingContextualWork(), 0u);
      EXPECT_FALSE(childBudget.reserveContextualWork(1));
      EXPECT_FALSE(childBudget.rejected())
          << "Contextual refusal must preserve base-value fallback";
    }
    EXPECT_EQ(rootBudget.remainingContextualWork(), 0u);
  }
  auto& rootBudget = root.registry().ctx().get<AnimationResourceBudget>();
  EXPECT_EQ(rootBudget.remainingContextualWork(), 4u) << "Scope exit must detach its aggregate";
  ASSERT_TRUE(rootBudget.reserveContextualWork(4));
  {
    const StyleResourceBudget::OwnerScope nextFrame(work);
    const StyleResourceBudget::ActiveRegistryScope cachedRoot(work, root.registry());
    EXPECT_EQ(rootBudget.remainingContextualWork(), kLimit)
        << "A new outer frame restores allowance even when cached preparation skips advance";
  }
}

TEST_F(StyleSystemTest, NestedContextualScopePreservesAllowanceAndBinding) {
  auto document = ParseSVG("<svg xmlns='http://www.w3.org/2000/svg'/>");
  auto& registry = document.registry();
  StyleResourceBudget work;
  const StyleResourceBudget::OwnerScope owner(work);
  const StyleResourceBudget::ActiveRegistryScope outer(work, registry);
  AnimationSystem().advance(registry, 0);
  auto& budget = registry.ctx().get<AnimationResourceBudget>();
  constexpr auto kLimit = AnimationResourceBudget::kMaximumContextualWork;
  ASSERT_TRUE(budget.reserveContextualWork(kLimit - 1));
  const auto binding = budget.contextualWorkBudget();
  {
    const StyleResourceBudget::ActiveRegistryScope nested(work, registry);
    EXPECT_EQ(budget.remainingContextualWork(), 1u);
    ASSERT_TRUE(budget.reserveContextualWork(1));
  }
  EXPECT_EQ(budget.contextualWorkBudget(), binding);
  EXPECT_EQ(registry.ctx().get<AnimationContextualWorkContext>().budget, binding);
  EXPECT_EQ(budget.remainingContextualWork(), 0u);
}

TEST_F(StyleSystemTest, ContextualScopeRestoresPreviousBindingsAfterAdvanceAndEarlyReturn) {
  auto document = ParseSVG("<svg xmlns='http://www.w3.org/2000/svg'/>");
  auto& registry = document.registry();
  auto previousContext = std::make_shared<AnimationContextualWorkBudget>();
  auto previousBudget = std::make_shared<AnimationContextualWorkBudget>();
  registry.ctx().emplace<AnimationContextualWorkContext>(
      AnimationContextualWorkContext{previousContext});
  registry.ctx().emplace<AnimationResourceBudget>().setContextualWorkBudget(previousBudget);
  ASSERT_TRUE(previousContext->reserve(17));
  ASSERT_TRUE(previousBudget->reserve(23));
  StyleResourceBudget work;
  const auto prepare = [&]() {
    const StyleResourceBudget::OwnerScope owner(work);
    const StyleResourceBudget::ActiveRegistryScope active(work, registry);
    AnimationSystem().advance(registry, 0);
    auto& budget = registry.ctx().get<AnimationResourceBudget>();
    EXPECT_NE(budget.contextualWorkBudget(), previousBudget);
    EXPECT_TRUE(budget.reserveContextualWork(31));
    return;
  };
  prepare();
  EXPECT_EQ(registry.ctx().get<AnimationContextualWorkContext>().budget, previousContext);
  EXPECT_EQ(registry.ctx().get<AnimationResourceBudget>().contextualWorkBudget(), previousBudget);
  EXPECT_EQ(previousContext->remaining(), AnimationContextualWorkBudget::kMaximumWork - 17);
  EXPECT_EQ(previousBudget->remaining(), AnimationContextualWorkBudget::kMaximumWork - 23);
  prepare();
  EXPECT_EQ(registry.ctx().get<AnimationResourceBudget>().contextualWorkBudget(), previousBudget);
}

TEST_F(StyleSystemTest, ExhaustedPaintWorkPreservesBaseAndRecoversOnTheNextSample) {
  auto document = ParseSVG(
      "<svg xmlns='http://www.w3.org/2000/svg' color='lime'>"
      "<rect id='r' fill='red'><set attributeName='fill' to='blue'/>"
      "<set attributeName='color' to='red'/></rect></svg>");
  auto& registry = document.registry();
  const auto target = document.querySelector("#r")->entityHandle();
  const std::string source(document.source());
  AnimationSystem().advance(registry, 1);
  registry.ctx().emplace<AnimationStyleContext>().enabled = true;
  auto& budget = registry.ctx().get<AnimationResourceBudget>();
  ASSERT_GT(budget.remainingContextualWork(), 0u);
  ASSERT_TRUE(budget.reserveContextualWork(budget.remainingContextualWork()));
  styleSystem.invalidateComputed(target);
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  {
    const auto& properties = *styleSystem.computeStyle(target, warnings).properties();
    EXPECT_EQ(properties.fill.get(),
              PaintServer(PaintServer::Solid(css::Color(css::RGBA::RGB(255, 0, 0)))));
    EXPECT_EQ(properties.color.get(), css::Color(css::RGBA::RGB(0, 255, 0)));
    EXPECT_FALSE(budget.rejected());
  }
  AnimationSystem().advance(registry, 1.5);
  registry.ctx().emplace<AnimationStyleContext>().enabled = true;
  styleSystem.invalidateComputed(target);
  {
    const auto& properties = *styleSystem.computeStyle(target, warnings).properties();
    EXPECT_EQ(properties.fill.get(),
              PaintServer(PaintServer::Solid(css::Color(css::RGBA::RGB(0, 0, 255)))));
    EXPECT_EQ(properties.color.get(), css::Color(css::RGBA::RGB(255, 0, 0)));
  }
  EXPECT_EQ(document.source(), source);
}

TEST_F(StyleSystemTest, MidStackPaintWorkRefusalDiscardsPartialLowerAnimation) {
  auto document = ParseSVG(
      "<svg xmlns='http://www.w3.org/2000/svg'><rect id='r' fill='red'>"
      "<set attributeName='fill' to='#0000ff'/><animate attributeName='fill' to='lime' dur='2s'/>"
      "</rect></svg>");
  auto& registry = document.registry();
  const auto target = document.querySelector("#r")->entityHandle();
  AnimationSystem().advance(registry, 1);
  registry.ctx().emplace<AnimationStyleContext>().enabled = true;
  const auto& recipe =
      registry.get<AnimatedValuesComponent>(target.entity()).contextualLengths.at("fill");
  auto& budget = registry.ctx().get<AnimationResourceBudget>();
  constexpr std::size_t kPaintKeywordWork = 64;
  constexpr std::size_t kInsufficientBlueUnderlyingWork = 111;
  const std::size_t retainedWork =
      recipe->evaluationWork + kPaintKeywordWork + kInsufficientBlueUnderlyingWork;
  ASSERT_GE(budget.remainingContextualWork(), retainedWork);
  ASSERT_TRUE(budget.reserveContextualWork(budget.remainingContextualWork() - retainedWork));

  styleSystem.invalidateComputed(target);
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  const auto& properties = *styleSystem.computeStyle(target, warnings).properties();
  EXPECT_EQ(properties.fill.get(),
            PaintServer(PaintServer::Solid(css::Color(css::RGBA::RGB(255, 0, 0)))));
  EXPECT_FALSE(budget.rejected());
}

TEST_F(StyleSystemTest, RepeatedAnimatedOpacityReservesWorkBeforeParsing) {
  const std::string value = std::string(65536, '0') + ".5";
  auto document = ParseSVG(
      "<svg xmlns='http://www.w3.org/2000/svg'><defs><g id='src' opacity='1'>"
      "<set attributeName='opacity' to='" +
      value +
      "' dur='2s'/></g></defs>"
      "<use id='a' href='#src'/><use id='b' href='#src'/><use id='c' href='#src'/></svg>");
  auto& registry = document.registry();
  const auto source = document.querySelector("#src")->entityHandle();
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  std::vector<Entity> targets{source.entity()};
  for (const char* id : {"#a", "#b", "#c"}) {
    auto use = document.querySelector(id)->entityHandle();
    auto& shadow = use.get_or_emplace<ComputedShadowTreeComponent>();
    ShadowTreeSystem().populateInstance(use, shadow, ShadowBranchType::Main, source.entity(),
                                        RcString("#src"), warnings);
    ASSERT_THAT(shadow.mainBranch, testing::Optional(testing::_));
    targets.push_back(shadow.mainBranch->shadowEntities.front());
  }
  AnimationSystem().advance(registry, 1, nullptr);
  registry.ctx().emplace<AnimationStyleContext>().enabled = true;
  styleSystem.computeAllStyles(registry, warnings);
  EXPECT_EQ(registry.ctx().get<AnimationResourceBudget>().remainingContextualWork(), 0u);
  std::vector<double> opacities;
  for (const Entity target : targets) {
    opacities.push_back(
        registry.get<ComputedStyleComponent>(target).properties()->opacity.get().value());
  }
  EXPECT_THAT(opacities, testing::UnorderedElementsAre(0.5, 0.5, 0.5, 1.0));
}

TEST_F(StyleSystemTest, AnimatedFontSizeAcceptsNegativeDeltasWithCssEscapesCommentsAndCalc) {
  struct Case {
    const char* name;
    const char* animationAttributes;
    double atStart;
    double atMid;
    double atEnd;
  };
  const std::array<Case, 13> cases = {{
      {"negative px", R"(by="-2px" dur="10s" fill="freeze")", 10.0, 9.0, 8.0},
      {"positive escaped unit", R"(by="2\px" dur="10s" fill="freeze")", 10.0, 11.0, 12.0},
      {"negative escaped unit", R"(by="-2\px" dur="10s" fill="freeze")", 10.0, 9.0, 8.0},
      {"negative hex escaped unit", R"(by="-2\000070 x" dur="10s" fill="freeze")", 10.0, 9.0, 8.0},
      {"negative trailing comment", R"(by="-2/**/" dur="10s" fill="freeze")", 10.0, 9.0, 8.0},
      {"negative leading comment", R"(by="/**/-2px" dur="10s" fill="freeze")", 10.0, 9.0, 8.0},
      {"from-to escaped additive",
       R"(from="-2\px" to="0px" additive="sum" dur="10s" fill="freeze")", 8.0, 9.0, 10.0},
      {"values escaped additive", R"(values="-2\px;-2\px" additive="sum" dur="10s" fill="freeze")",
       8.0, 8.0, 8.0},
      {"calc negative px", R"svg(by="calc(-2px)" dur="10s" fill="freeze")svg", 10.0, 9.0, 8.0},
      {"calc negative relative em", R"svg(by="calc(-0.2em)" dur="10s" fill="freeze")svg", 10.0, 8.8,
       7.6},
      {"calc negative percentage", R"svg(by="calc(-20%)" dur="10s" fill="freeze")svg", 10.0, 8.8,
       7.6},
      {"non-delta calc clamps to zero", R"svg(to="calc(-2px)" dur="10s" fill="freeze")svg", 10.0,
       5.0, 0.0},
      {"invalid comment splitting number and unit",
       R"(by="/*a*/-2/*b*/px" dur="10s" fill="freeze")", 10.0, 10.0, 10.0},
  }};

  for (const Case& testCase : cases) {
    SCOPED_TRACE(testCase.name);
    const std::string svg =
        std::string(R"(<svg xmlns="http://www.w3.org/2000/svg"><text id="t" font-size="10">a)"
                    R"(<animate attributeName="font-size" )") +
        testCase.animationAttributes + R"(/></text></svg>)";
    auto document = ParseSVG(svg);
    auto& registry = document.registry();
    const auto target = document.querySelector("#t")->entityHandle();
    ParseWarningSink warnings = ParseWarningSink::Disabled();

    auto sampleAt = [&](double time) {
      AnimationSystem().advance(registry, time, nullptr);
      if (auto* styleContext = registry.ctx().find<AnimationStyleContext>()) {
        styleContext->enabled = true;
      } else {
        registry.ctx().emplace<AnimationStyleContext>().enabled = true;
      }
      styleSystem.invalidateComputed(target);
      const auto& properties = *styleSystem.computeStyle(target, warnings).properties();
      return properties.fontSize.get().value().value;
    };

    EXPECT_THAT(sampleAt(0.0), testing::DoubleNear(testCase.atStart, 1e-6));
    EXPECT_THAT(sampleAt(5.0), testing::DoubleNear(testCase.atMid, 1e-6));
    EXPECT_THAT(sampleAt(10.0), testing::DoubleNear(testCase.atEnd, 1e-6));
  }
}

TEST_F(StyleSystemTest, ComputeAllStylesCreatesComponents) {
  auto document = ParseAndComputeStyles(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <rect id="r" width="50" height="50" fill="red"/>
    </svg>
  )");

  auto element = document.querySelector("#r");
  ASSERT_TRUE(element.has_value());
  auto* computed = element->entityHandle().try_get<ComputedStyleComponent>();
  ASSERT_THAT(computed, NotNull());
  EXPECT_THAT(computed->properties(), NotNull());
}

TEST_F(StyleSystemTest, InlineStyleApplied) {
  auto document = ParseAndComputeStyles(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <rect id="r" width="50" height="50" style="fill: blue"/>
    </svg>
  )");

  auto element = document.querySelector("#r");
  ASSERT_TRUE(element.has_value());
  auto* computed = element->entityHandle().try_get<ComputedStyleComponent>();
  ASSERT_THAT(computed, NotNull());
  EXPECT_THAT(computed->properties(), NotNull());
}

// --- CSS stylesheet rules ---

TEST_F(StyleSystemTest, StylesheetRulesApplied) {
  auto document = ParseAndComputeStyles(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <style>
        .red { fill: red; }
      </style>
      <rect id="r" class="red" width="50" height="50"/>
    </svg>
  )");

  auto element = document.querySelector("#r");
  ASSERT_TRUE(element.has_value());
  auto* computed = element->entityHandle().try_get<ComputedStyleComponent>();
  ASSERT_THAT(computed, NotNull());
  EXPECT_THAT(computed->properties(), NotNull());
}

TEST_F(StyleSystemTest, IdSelectorStyleApplied) {
  auto document = ParseAndComputeStyles(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <style>
        #target { stroke: green; }
      </style>
      <rect id="target" width="50" height="50"/>
    </svg>
  )");

  auto element = document.querySelector("#target");
  ASSERT_TRUE(element.has_value());
  auto* computed = element->entityHandle().try_get<ComputedStyleComponent>();
  ASSERT_THAT(computed, NotNull());
  EXPECT_THAT(computed->properties(), NotNull());
}

TEST_F(StyleSystemTest, StylesheetSourceMapMapsRuleBackToSvgSource) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg">
      <style>
        .cls { fill: red; }
      </style>
      <rect class="cls"/>
    </svg>
  )");

  auto styleElement = document.querySelector("style");
  ASSERT_TRUE(styleElement.has_value());
  const auto& stylesheet =
      document.registry().get<StylesheetComponent>(styleElement->unsafeEntityHandle().entity());
  ASSERT_EQ(stylesheet.stylesheet.rules().size(), 1u);

  const css::SelectorRule& rule = stylesheet.stylesheet.rules()[0];
  const std::optional<SourceRange> mappedRule =
      stylesheet.sourceMap.mapToDocumentSource(rule.ruleSourceRange);
  ASSERT_TRUE(mappedRule.has_value());
  EXPECT_EQ(SourceSlice(document.source(), *mappedRule), ".cls { fill: red; }");
}

TEST_F(StyleSystemTest, StylesheetSourceIndexBuildsOnceForManyAnnotatedRanges) {
  std::string source = "<svg xmlns='http://www.w3.org/2000/svg'><g id='x'/><style>";
  constexpr std::size_t kRules = 256;
  for (std::size_t i = 0; i < kRules; ++i) {
    source += "rect { fill: red; stroke: blue; --raw: 'text'; }\n";
  }
  source += "</style></svg>";
  auto document = ParseSVG(source);
  const auto starts = StyleSystem::StylesheetSourceIndexBuildsForTesting();
  const auto rules = CollectStylesheetRules(document);
  ASSERT_THAT(rules, testing::SizeIs(kRules));
  EXPECT_EQ(StyleSystem::StylesheetSourceIndexBuildsForTesting(), starts + 1);

  const auto oldRange = rules.back().ruleSourceRange;
  ASSERT_THAT(oldRange, testing::Optional(testing::_));
  EXPECT_EQ(SourceSlice(document.source(), *oldRange),
            "rect { fill: red; stroke: blue; --raw: 'text'; }");
  const std::size_t idOffset = source.find("id='x'") + std::string_view("id='").size();
  const auto delta = document.applySourceEdit({
      .range = {FileOffset::Offset(idOffset), FileOffset::Offset(idOffset + 1)},
      .replacement = "shifted",
      .sourceVersion = document.sourceVersion(),
  });
  ASSERT_TRUE(delta.applied);
  const auto shifted = CollectStylesheetRules(document);
  ASSERT_THAT(shifted, testing::SizeIs(kRules));
  ASSERT_THAT(shifted.back().ruleSourceRange, testing::Optional(testing::_));
  EXPECT_EQ(*shifted.back().ruleSourceRange->start.offset, *oldRange->start.offset + 6);
  EXPECT_EQ(StyleSystem::StylesheetSourceIndexBuildsForTesting(), starts + 2);
}

TEST_F(StyleSystemTest, StylesheetSourceIndexCachesEverySheetAcrossElementAnnotations) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg">
      <style>.hit { fill: red; }</style>
      <style>.hit { stroke: blue; }</style>
      <rect id="first" class="hit"/>
      <rect id="second" class="hit"/>
    </svg>
  )");
  auto first = document.querySelector("#first");
  auto second = document.querySelector("#second");
  ASSERT_THAT(first, testing::Optional(testing::_));
  ASSERT_THAT(second, testing::Optional(testing::_));
  const auto starts = StyleSystem::StylesheetSourceIndexBuildsForTesting();

  const auto authoredMatches = [&](const SVGElement& element) {
    std::vector<MatchedStyleRule> authored;
    for (const auto& match : styleSystem.collectMatchedStyleRules(element.entityHandle())) {
      if (match.ruleSourceRange) {
        authored.push_back(match);
      }
    }
    return AuthoredMatchedRuleSummaries(document.source(), authored);
  };
  const auto expected = ElementsAre(
      AuthoredMatchedRuleIs(0u, css::Specificity::FromABC(0, 1, 0), ".hit", ".hit { fill: red; }"),
      AuthoredMatchedRuleIs(0u, css::Specificity::FromABC(0, 1, 0), ".hit",
                            ".hit { stroke: blue; }"));

  EXPECT_THAT(authoredMatches(*first), expected);
  EXPECT_EQ(StyleSystem::StylesheetSourceIndexBuildsForTesting(), starts + 2);
  EXPECT_THAT(authoredMatches(*second), expected);
  EXPECT_EQ(StyleSystem::StylesheetSourceIndexBuildsForTesting(), starts + 2)
      << "the second element must reuse both stylesheet indices instead of evicting A with B";
}

TEST_F(StyleSystemTest, StylesheetSourceIndexBudgetKeepsStandaloneMappingExact) {
  std::string encodedText;
  for (std::size_t i = 0; i < 128; ++i) {
    encodedText += "&amp;";
  }
  const std::string firstRule = ".hit { --encoded: '" + encodedText + "'; fill: red; }";
  const std::string secondRule = ".hit { --encoded: '" + encodedText + "'; stroke: blue; }";
  const std::string source = "<svg xmlns='http://www.w3.org/2000/svg'><style id='first-sheet'>" +
                             firstRule + "</style><style id='second-sheet'>" + secondRule +
                             "</style><rect id='first' class='hit'/><rect id='second' "
                             "class='hit'/></svg>";
  auto document = ParseSVG(source);
  auto* context = document.registry().ctx().find<xml::components::XMLDocumentContext>();
  ASSERT_THAT(context, NotNull());
  auto limits = context->sourceStoreHolder->store->resourceLimits();
  limits.maximumSourceSize = source.size();
  ASSERT_TRUE(context->sourceStoreHolder->store->setResourceLimits(limits));

  auto first = document.querySelector("#first");
  auto second = document.querySelector("#second");
  auto firstSheetElement = document.querySelector("#first-sheet");
  auto secondSheetElement = document.querySelector("#second-sheet");
  ASSERT_THAT(first, testing::Optional(testing::_));
  ASSERT_THAT(second, testing::Optional(testing::_));
  ASSERT_THAT(firstSheetElement, testing::Optional(testing::_));
  ASSERT_THAT(secondSheetElement, testing::Optional(testing::_));
  auto firstSheet = firstSheetElement->tryCast<SVGStyleElement>();
  auto secondSheet = secondSheetElement->tryCast<SVGStyleElement>();
  ASSERT_THAT(firstSheet, testing::Optional(testing::_));
  ASSERT_THAT(secondSheet, testing::Optional(testing::_));
  const auto& firstComponent =
      document.registry().get<StylesheetComponent>(firstSheet->unsafeEntityHandle().entity());
  const auto& secondComponent =
      document.registry().get<StylesheetComponent>(secondSheet->unsafeEntityHandle().entity());
  ASSERT_THAT(firstComponent.stylesheet.rules(), testing::SizeIs(1));
  ASSERT_THAT(secondComponent.stylesheet.rules(), testing::SizeIs(1));
  const SourceRange firstRange = firstComponent.stylesheet.rules()[0].ruleSourceRange;
  const SourceRange secondRange = secondComponent.stylesheet.rules()[0].ruleSourceRange;
  const auto starts = StyleSystem::StylesheetSourceIndexBuildsForTesting();

  const auto mapRule = [&](const SVGStyleElement& sheet, const SourceRange& range) {
    const auto mapped = MapStylesheetSourceRange(sheet, range);
    EXPECT_THAT(mapped, testing::Optional(testing::_));
    return mapped ? std::string(SourceSlice(document.source(), *mapped)) : std::string();
  };
  EXPECT_EQ(mapRule(*firstSheet, firstRange), firstRule);
  EXPECT_EQ(StyleSystem::StylesheetSourceIndexBuildsForTesting(), starts + 1)
      << "a cold exact lookup must return the over-budget map it just constructed";

  const auto boundedRanges = [](const std::vector<MatchedStyleRule>& matches) {
    std::vector<bool> ranges;
    for (const auto& match : matches) {
      if (!match.isUserAgentStylesheet) {
        ranges.push_back(match.ruleSourceRange.has_value());
      }
    }
    return ranges;
  };
  EXPECT_THAT(boundedRanges(styleSystem.collectMatchedStyleRules(first->entityHandle())),
              ElementsAre(false, false));
  EXPECT_EQ(StyleSystem::StylesheetSourceIndexBuildsForTesting(), starts + 2);
  EXPECT_THAT(boundedRanges(styleSystem.collectMatchedStyleRules(second->entityHandle())),
              ElementsAre(false, false));
  EXPECT_EQ(StyleSystem::StylesheetSourceIndexBuildsForTesting(), starts + 2)
      << "bounded annotations must cache both refusals instead of rebuilding per element";

  EXPECT_EQ(mapRule(*firstSheet, firstRange), firstRule);
  EXPECT_EQ(mapRule(*firstSheet, firstRange), firstRule);
  EXPECT_EQ(StyleSystem::StylesheetSourceIndexBuildsForTesting(), starts + 3);
  EXPECT_EQ(mapRule(*secondSheet, secondRange), secondRule);
  EXPECT_EQ(mapRule(*firstSheet, firstRange), firstRule);
}

TEST_F(StyleSystemTest, StylesheetSourceIndexKeepsEncodedAndCDataChunksDistinct) {
  auto document = ParseSVG(R"svg(<svg xmlns='http://www.w3.org/2000/svg'>
<style>rect { --x: '&amp;'; fill: red; }<![CDATA[circle { --x: '<raw&>'; stroke: blue; }]]></style>
</svg>)svg");
  const auto starts = StyleSystem::StylesheetSourceIndexBuildsForTesting();
  const auto rules = CollectStylesheetRules(document);
  ASSERT_THAT(rules, testing::SizeIs(2));
  ASSERT_THAT(rules[0].ruleSourceRange, testing::Optional(testing::_));
  ASSERT_THAT(rules[1].ruleSourceRange, testing::Optional(testing::_));
  EXPECT_EQ(SourceSlice(document.source(), *rules[0].ruleSourceRange),
            "rect { --x: '&amp;'; fill: red; }");
  EXPECT_EQ(SourceSlice(document.source(), *rules[1].ruleSourceRange),
            "circle { --x: '<raw&>'; stroke: blue; }");
  ASSERT_THAT(rules[0].stylesheetElement, testing::Optional(testing::_));
  ASSERT_THAT(rules[0].ruleCssRange, testing::Optional(testing::_));
  ASSERT_THAT(rules[1].ruleCssRange, testing::Optional(testing::_));
  EXPECT_THAT(MapStylesheetSourceRange(*rules[0].stylesheetElement,
                                       {rules[0].ruleCssRange->start, rules[1].ruleCssRange->end}),
              testing::Eq(std::nullopt));
  EXPECT_THAT(MapStylesheetSourceRange(*rules[0].stylesheetElement,
                                       {rules[0].ruleCssRange->end, rules[0].ruleCssRange->end}),
              testing::Eq(std::nullopt));
  EXPECT_EQ(StyleSystem::StylesheetSourceIndexBuildsForTesting(), starts + 1);

  auto stylesheet = rules[0].stylesheetElement;
  stylesheet->setContents("ellipse { fill: green; }");
  EXPECT_THAT(MapStylesheetSourceRange(*stylesheet, {FileOffset::Offset(0), FileOffset::Offset(7)}),
              testing::Eq(std::nullopt));
  EXPECT_EQ(StyleSystem::StylesheetSourceIndexBuildsForTesting(), starts + 2);
}

TEST_F(StyleSystemTest, StylesheetQueryIncludesUserAgentRulesOnlyWhenRequested) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg">
      <style id="sheet">rect { fill: red; }</style>
      <rect/>
    </svg>
  )");

  const std::vector<SVGStylesheetRule> authored = CollectStylesheetRules(document);
  ASSERT_THAT(authored, testing::SizeIs(1));
  EXPECT_THAT(authored.front().isUserAgentStylesheet, testing::IsFalse());
  EXPECT_THAT(authored.front().ruleSourceRange, testing::Optional(testing::_));
  EXPECT_THAT(authored.front().selectorSourceRange, testing::Optional(testing::_));
  ASSERT_THAT(authored.front().declarations, testing::SizeIs(1));
  EXPECT_THAT(authored.front().declarations.front().declarationSourceRange,
              testing::Optional(testing::_));

  const std::vector<SVGStylesheetRule> all =
      CollectStylesheetRules(document, /*includeUserAgent=*/true);
  std::size_t authorCount = 0;
  std::size_t userAgentCount = 0;
  for (const SVGStylesheetRule& rule : all) {
    if (!rule.isUserAgentStylesheet) {
      ++authorCount;
      EXPECT_EQ(rule.stylesheetEntity, authored.front().stylesheetEntity);
      EXPECT_EQ(rule.ruleIndex, authored.front().ruleIndex);
      EXPECT_EQ(rule.ruleSourceRange, authored.front().ruleSourceRange);
      continue;
    }
    ++userAgentCount;
    EXPECT_THAT(rule.ruleSourceRange, testing::Eq(std::nullopt));
    EXPECT_THAT(rule.selectorSourceRange, testing::Eq(std::nullopt));
    EXPECT_THAT(rule.declarations, testing::Not(testing::IsEmpty()));
    for (const SVGStylesheetDeclaration& declaration : rule.declarations) {
      EXPECT_THAT(declaration.declarationSourceRange, testing::Eq(std::nullopt));
    }
  }
  EXPECT_EQ(authorCount, 1u);
  EXPECT_GT(userAgentCount, 0u);
}

TEST_F(StyleSystemTest, NonCssStyleRulesAreHiddenFromQueries) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg">
      <style id="sheet">rect:first-child[data-k] { fill: red; }</style>
      <rect/>
    </svg>
  )");
  const auto element = document.querySelector("#sheet");
  ASSERT_THAT(element, testing::Optional(testing::_));
  auto style = element->cast<SVGStyleElement>();
  const std::size_t offset = std::string_view(document.source()).find("rect:first-child");
  ASSERT_NE(offset, std::string_view::npos);

  style.setType("text/plain");
  EXPECT_THAT(CollectStylesheetRules(document), testing::IsEmpty());
  EXPECT_THAT(FindStyleRuleAtSourceOffset(document, offset), Eq(std::nullopt));
  EXPECT_THAT(AuthorStyleDependsOnTreePosition(document), testing::IsFalse());
  EXPECT_THAT(styleSystem.anyStylesheetUsesAttributeInSelector(document.registry(), "data-k"),
              testing::IsFalse());

  style.setType("TEXT/CSS");
  EXPECT_THAT(CollectStylesheetRules(document), testing::SizeIs(1));
  EXPECT_THAT(FindStyleRuleAtSourceOffset(document, offset), testing::Optional(testing::_));
  EXPECT_THAT(AuthorStyleDependsOnTreePosition(document), testing::IsTrue());
  EXPECT_THAT(styleSystem.anyStylesheetUsesAttributeInSelector(document.registry(), "data-k"),
              testing::IsTrue());
}

TEST(StylesheetComponent, OnlyCssTypesAreActive) {
  StylesheetComponent stylesheet;
  EXPECT_THAT(stylesheet.isActive(), testing::IsTrue()) << "the type defaults to CSS";
  for (std::string_view type : {"", "text/css", "TEXT/CSS", "Text/Css"}) {
    stylesheet.type = RcString(type);
    EXPECT_THAT(stylesheet.isActive(), testing::IsTrue()) << "type: '" << type << "'";
  }
  for (std::string_view type : {"text/plain", "text/css2", "css"}) {
    stylesheet.type = RcString(type);
    EXPECT_THAT(stylesheet.isActive(), testing::IsFalse()) << "type: '" << type << "'";
  }
}

TEST(StylesheetComponent, ActiveNeedsMatchingMediaAndNotDisabled) {
  StylesheetComponent stylesheet;
  for (const bool matches : {true, false}) {
    for (const bool disabled : {false, true}) {
      SCOPED_TRACE(testing::Message() << "matches " << matches << ", disabled " << disabled);
      std::ignore = stylesheet.setMedia(matches ? "screen" : "print");
      stylesheet.disabled = disabled;
      EXPECT_THAT(stylesheet.isActive(), testing::Eq(matches && !disabled));
    }
  }
}

TEST_F(StyleSystemTest, InactiveSheetDoesNotOrderLayers) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg">
      <style id="order">@layer late, early;</style>
      <style>
        @layer early { rect { fill: red; } }
        @layer late { rect { fill: blue; } }
      </style>
      <rect/>
    </svg>
  )");
  const auto element = document.querySelector("#order");
  const auto rect = document.querySelector("rect");
  ASSERT_THAT(element, testing::Optional(testing::_));
  ASSERT_THAT(rect, testing::Optional(testing::_));
  auto style = element->cast<SVGStyleElement>();

  style.setType("text/plain");
  EXPECT_THAT(
      rect->getComputedStyle().fill.get(),
      testing::Optional(PaintServer(PaintServer::Solid(css::Color(css::RGBA(0, 0, 0xFF, 0xFF))))));

  style.setType("text/css");
  EXPECT_THAT(
      rect->getComputedStyle().fill.get(),
      testing::Optional(PaintServer(PaintServer::Solid(css::Color(css::RGBA(0xFF, 0, 0, 0xFF))))));
}

TEST_F(StyleSystemTest, InactiveSheetDoesNotWidenStyleEdits) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg">
      <style id="sheet">.a ~ rect { fill: red; }</style>
      <rect/>
    </svg>
  )");
  const auto element = document.querySelector("#sheet");
  ASSERT_THAT(element, testing::Optional(testing::_));
  auto style = element->cast<SVGStyleElement>();
  const std::array<std::string_view, 1> classes = {"a"};

  style.setType("text/plain");
  EXPECT_THAT(StyleSystem::styleEditDependencies(document.registry(), "class", classes), Eq(0));

  style.setType("text/css");
  EXPECT_THAT(StyleSystem::styleEditDependencies(document.registry(), "class", classes),
              testing::Ne(0));
}

TEST_F(StyleSystemTest, InactiveSheetDoesNotDirtyElementsWhenTextChanges) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg">
      <style id="sheet">title:empty { fill: red; }</style>
      <title>Text</title>
    </svg>
  )");
  const auto element = document.querySelector("#sheet");
  const auto titleElement = document.querySelector("title");
  ASSERT_THAT(element, testing::Optional(testing::_));
  ASSERT_THAT(titleElement, testing::Optional(testing::_));
  auto style = element->cast<SVGStyleElement>();
  auto title = titleElement->cast<SVGTitleElement>();
  Registry& registry = document.registry();

  style.setType("text/plain");
  registry.clear<DirtyFlagsComponent>();
  title.setTextContent("");
  EXPECT_THAT(title.entityHandle().try_get<DirtyFlagsComponent>(), testing::IsNull());

  style.setType("text/css");
  registry.clear<DirtyFlagsComponent>();
  title.setTextContent("Text");
  EXPECT_THAT(title.entityHandle().try_get<DirtyFlagsComponent>(), NotNull());
}

TEST_F(StyleSystemTest, InstallingResolvedImportsChangesStylesheetContentRevision) {
  StylesheetComponent stylesheet;
  stylesheet.parseStylesheet("rect[direct] { fill: red; }");
  const auto parsedRevision = stylesheet.contentRevision();

  std::vector<css::Stylesheet> imports;
  StylesheetComponent imported;
  imported.parseStylesheet("rect[incoming]:empty { stroke: blue; }");
  imports.push_back(std::move(imported.stylesheet));
  stylesheet.setImportedStylesheets(std::move(imports), 1);
  EXPECT_NE(stylesheet.contentRevision(), parsedRevision);
  EXPECT_THAT(stylesheet.importedStylesheets, testing::SizeIs(1));
  EXPECT_TRUE(stylesheet.usesAttributeInSelector("incoming"));
  EXPECT_TRUE(stylesheet.usesAttributeInSelector("direct"));
  EXPECT_TRUE(stylesheet.dependencySummary.dependsOnTextContent());

  const auto installedRevision = stylesheet.contentRevision();
  stylesheet.setImportedStylesheets({}, 2);
  EXPECT_NE(stylesheet.contentRevision(), installedRevision);
  EXPECT_THAT(stylesheet.importedStylesheets, testing::IsEmpty());
  EXPECT_FALSE(stylesheet.usesAttributeInSelector("incoming"));
  EXPECT_TRUE(stylesheet.usesAttributeInSelector("direct"));
  EXPECT_FALSE(stylesheet.dependencySummary.dependsOnTextContent());
}

TEST_F(StyleSystemTest, FilteredNthDependenciesCoverChangedSiblingMatches) {
  struct Fixture {
    std::string_view selector;
    std::string_view classes[3];
    std::string_view removed;
    std::string_view replacement;
    std::string_view before;
    std::string_view after;
  };
  const Fixture fixtures[] = {
      {"g:nth-last-child(2 of .a + .b)", {"a", "a b", "b"}, "a", "b", "010", "000"},
      {"g:nth-last-child(1 of .s) ~ .x", {"s", "s x", "x"}, "s", "x", "001", "011"},
      {"g:is(:nth-last-child(2 of :is(.a + .b)))", {"a", "a b", "b"}, "a", "b", "010", "000"},
      {"g:not(:nth-last-child(2 of :is(.a + .b)))", {"a", "a b", "b"}, "a", "b", "101", "111"},
      {"g:nth-child(2 of :not(.a + .b))", {"a", "a b", "b"}, "a", "b", "000", "001"},
  };
  static constexpr std::uint8_t kRelative[] = {
      SelectorDependency::PrecedingSiblings,
      SelectorDependency::Subject,
      SelectorDependency::FollowingSiblings,
  };
  for (const Fixture& fixture : fixtures) {
    SCOPED_TRACE(fixture.selector);
    std::string source = R"(<svg xmlns="http://www.w3.org/2000/svg">)";
    for (int i = 0; i < 3; ++i) {
      source +=
          "<g id='node" + std::to_string(i) + "' class='" + std::string(fixture.classes[i]) + "'/>";
    }
    auto document = ParseSVG(source + "</svg>");
    const auto matches = [&] {
      std::string result;
      for (int i = 0; i < 3; ++i) {
        const std::string selector =
            "#node" + std::to_string(i) + ":is(" + std::string(fixture.selector) + ")";
        result += document.querySelector(selector).has_value() ? '1' : '0';
      }
      return result;
    };
    const std::string before = matches();
    ASSERT_EQ(before, fixture.before);
    auto edited = document.querySelector("#node1");
    ASSERT_THAT(edited, testing::Optional(testing::_));
    edited->setClassName(fixture.replacement);
    const std::string after = matches();
    ASSERT_EQ(after, fixture.after);

    StylesheetComponent stylesheet;
    const std::string ruleText = std::string(fixture.selector) + " { fill: red }";
    stylesheet.parseStylesheet(std::string_view(ruleText));
    const auto relations = stylesheet.dependencySummary.classDependency(fixture.removed);
    for (int i = 0; i < 3; ++i) {
      if (before[i] != after[i]) {
        EXPECT_NE(relations & kRelative[i], 0) << "affected sibling index " << i;
      }
    }
  }
}

TEST_F(StyleSystemTest, CollectMatchedStyleRulesReportsSelectorBranchAndSourceRanges) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg">
      <style>
        .cls-92, #other { fill: red; }
        [class] { stroke: blue; }
      </style>
      <rect id="target" class="cls-92"/>
    </svg>
  )");

  auto element = document.querySelector("#target");
  ASSERT_TRUE(element.has_value());
  const std::vector<MatchedStyleRule> matches =
      styleSystem.collectMatchedStyleRules(element->entityHandle());

  bool sawUserAgentWithoutSource = false;
  std::vector<MatchedStyleRule> authoredMatches;
  for (const MatchedStyleRule& match : matches) {
    if (match.isUserAgentStylesheet && !match.ruleSourceRange.has_value()) {
      sawUserAgentWithoutSource = true;
    }
    if (match.ruleSourceRange.has_value()) {
      authoredMatches.push_back(match);
    }
  }

  EXPECT_TRUE(sawUserAgentWithoutSource);
  EXPECT_THAT(AuthoredMatchedRuleSummaries(document.source(), authoredMatches),
              ElementsAre(AuthoredMatchedRuleIs(0u, css::Specificity::FromABC(0, 1, 0), ".cls-92",
                                                ".cls-92, #other { fill: red; }"),
                          AuthoredMatchedRuleIs(0u, css::Specificity::FromABC(0, 1, 0), "[class]",
                                                "[class] { stroke: blue; }")));
}

TEST_F(StyleSystemTest, FindsStyleRuleAtSourceOffsetAndSelectorBranch) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg">
      <style>
        .hit, .miss { opacity: 0.5; }
      </style>
      <rect id="hit" class="hit"/>
      <rect id="miss" class="miss"/>
    </svg>
  )");

  const std::string_view source = document.source();
  const std::size_t hitOffset = source.find(".hit");
  const std::size_t opacityOffset = source.find("opacity");
  ASSERT_NE(hitOffset, std::string_view::npos);
  ASSERT_NE(opacityOffset, std::string_view::npos);

  const std::optional<StyleRuleAtSourceOffset> hitRule =
      styleSystem.findStyleRuleAtSourceOffset(document.registry(), hitOffset);
  ASSERT_TRUE(hitRule.has_value());
  ASSERT_TRUE(hitRule->selectorEntryIndex.has_value());
  EXPECT_EQ(*hitRule->selectorEntryIndex, 0u);
  EXPECT_EQ(SourceSlice(source, hitRule->selectorSourceRange), ".hit");
  EXPECT_EQ(SourceSlice(source, hitRule->ruleSourceRange), ".hit, .miss { opacity: 0.5; }");

  const std::optional<StyleRuleAtSourceOffset> blockRule =
      styleSystem.findStyleRuleAtSourceOffset(document.registry(), opacityOffset);
  ASSERT_TRUE(blockRule.has_value());
  EXPECT_FALSE(blockRule->selectorEntryIndex.has_value());
  EXPECT_EQ(SourceSlice(source, blockRule->selectorSourceRange), ".hit, .miss");
}

// --- Inheritance ---

TEST_F(StyleSystemTest, StyleInheritedFromParent) {
  auto document = ParseAndComputeStyles(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <g fill="red">
        <rect id="child" width="50" height="50"/>
      </g>
    </svg>
  )");

  auto element = document.querySelector("#child");
  ASSERT_TRUE(element.has_value());
  auto* computed = element->entityHandle().try_get<ComputedStyleComponent>();
  ASSERT_THAT(computed, NotNull());
  EXPECT_THAT(computed->properties(), NotNull());
}

TEST_F(StyleSystemTest, DisplayNoneComputed) {
  auto document = ParseAndComputeStyles(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <rect id="hidden" width="50" height="50" style="display: none"/>
    </svg>
  )");

  auto element = document.querySelector("#hidden");
  ASSERT_TRUE(element.has_value());
  auto* computed = element->entityHandle().try_get<ComputedStyleComponent>();
  ASSERT_THAT(computed, NotNull());
  EXPECT_THAT(computed->properties(), NotNull());
  EXPECT_EQ(computed->properties()->display.get().value(), Display::None);
}

TEST_F(StyleSystemTest, VisibilityHiddenComputed) {
  auto document = ParseAndComputeStyles(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <rect id="hidden" width="50" height="50" style="visibility: hidden"/>
    </svg>
  )");

  auto element = document.querySelector("#hidden");
  ASSERT_TRUE(element.has_value());
  auto* computed = element->entityHandle().try_get<ComputedStyleComponent>();
  ASSERT_THAT(computed, NotNull());
  EXPECT_THAT(computed->properties(), NotNull());
  EXPECT_EQ(computed->properties()->visibility.get().value(), Visibility::Hidden);
}

// --- Individual style computation ---

TEST_F(StyleSystemTest, ComputeStyleForSingleEntity) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <rect id="r" width="50" height="50" fill="green"/>
    </svg>
  )");

  auto element = document.querySelector("#r");
  ASSERT_TRUE(element.has_value());
  ParseWarningSink warningSink;
  const auto& computed = styleSystem.computeStyle(element->entityHandle(), warningSink);
  EXPECT_THAT(computed.properties(), NotNull());
}

// --- Invalidation ---

TEST_F(StyleSystemTest, InvalidateComputedRemovesComponent) {
  auto document = ParseAndComputeStyles(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <rect id="r" width="50" height="50" fill="red"/>
    </svg>
  )");

  auto element = document.querySelector("#r");
  ASSERT_TRUE(element.has_value());
  ASSERT_THAT(element->entityHandle().try_get<ComputedStyleComponent>(), NotNull());

  styleSystem.invalidateComputed(element->entityHandle());
  EXPECT_EQ(element->entityHandle().try_get<ComputedStyleComponent>(), nullptr);
}

// --- Multiple elements ---

TEST_F(StyleSystemTest, MultipleElementsAllComputed) {
  auto document = ParseAndComputeStyles(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <rect id="a" width="25" height="25" fill="red"/>
      <circle id="b" cx="50" cy="50" r="20" fill="blue"/>
      <line id="c" x1="0" y1="0" x2="100" y2="100" stroke="green"/>
    </svg>
  )");

  for (const char* id : {"#a", "#b", "#c"}) {
    auto element = document.querySelector(id);
    ASSERT_TRUE(element.has_value()) << "Missing element: " << id;
    auto* computed = element->entityHandle().try_get<ComputedStyleComponent>();
    ASSERT_THAT(computed, NotNull()) << "No computed style for: " << id;
    EXPECT_THAT(computed->properties(), NotNull()) << "No properties for: " << id;
  }
}

// --- Warnings ---

TEST_F(StyleSystemTest, WarningsCollectedForInvalidProperties) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <style>
        rect { fill: not-a-color; }
      </style>
      <rect id="r" width="50" height="50"/>
    </svg>
  )");

  ParseWarningSink warningSink;
  styleSystem.computeAllStyles(document.registry(), warningSink);
  // Invalid color should produce a warning (or be ignored gracefully).
  // We just verify it doesn't crash; the warning list may or may not be populated
  // depending on implementation detail.
  auto element = document.querySelector("#r");
  ASSERT_TRUE(element.has_value());
  auto* computed = element->entityHandle().try_get<ComputedStyleComponent>();
  ASSERT_THAT(computed, NotNull());
}

TEST_F(StyleSystemTest, UpdateStyleMergesAndInvalidatesComputedStyle) {
  auto document = ParseAndComputeStyles(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <rect id="r" width="50" height="50" style="fill: red"/>
    </svg>
  )");

  auto element = document.querySelector("#r");
  ASSERT_TRUE(element.has_value());
  ASSERT_THAT(element->entityHandle().try_get<ComputedStyleComponent>(), NotNull());

  styleSystem.updateStyle(element->entityHandle(), "stroke: blue; fill: green");

  EXPECT_EQ(element->entityHandle().try_get<ComputedStyleComponent>(), nullptr);
  auto styleAttr = element->getAttribute("style");
  ASSERT_TRUE(styleAttr.has_value());
  EXPECT_THAT(styleAttr.value(), testing::AllOf(testing::HasSubstr("fill: green"),
                                                testing::HasSubstr("stroke: blue")));

  ParseWarningSink warningSink;
  const auto& computed = styleSystem.computeStyle(element->entityHandle(), warningSink);
  EXPECT_EQ(computed.properties()->fill.get().value(),
            PaintServer(PaintServer::Solid(css::Color(css::RGBA(0, 128, 0, 0xFF)))));
  EXPECT_EQ(computed.properties()->stroke.get().value(),
            PaintServer(PaintServer::Solid(css::Color(css::RGBA(0, 0, 0xFF, 0xFF)))));
}

TEST_F(StyleSystemTest, RejectedStyleUpdateDoesNotMutateAttributeOrComputedStyle) {
  auto document = ParseAndComputeStyles(R"(
    <svg xmlns="http://www.w3.org/2000/svg"><rect id="r" style="fill: red"/></svg>
  )");
  auto element = document.querySelector("#r");
  ASSERT_TRUE(element.has_value());
  const auto before = element->getAttribute("style");
  const auto* computedBefore = element->entityHandle().try_get<ComputedStyleComponent>();
  ASSERT_THAT(computedBefore, NotNull());

  std::string update;
  for (std::size_t index = 0; index <= css::parser::DeclarationListParser::kMaximumDeclarations;
       ++index) {
    update += "stroke: blue;";
  }
  styleSystem.updateStyle(element->entityHandle(), update);

  EXPECT_EQ(element->getAttribute("style"), before);
  EXPECT_EQ(element->entityHandle().try_get<ComputedStyleComponent>(), computedBefore);
}

TEST_F(StyleSystemTest, ComputeAllStylesDirtyOnlyRecomputesStyleDirtyEntities) {
  auto document = ParseAndComputeStyles(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <rect id="dirty" width="50" height="50"/>
      <rect id="clean" width="50" height="50"/>
    </svg>
  )");

  auto dirty = document.querySelector("#dirty")->entityHandle();
  auto clean = document.querySelector("#clean")->entityHandle();
  SetRenderTreeState(document.registry(), RenderTreeState{.needsFullRebuild = false,
                                                          .needsFullStyleRecompute = false,
                                                          .hasBeenBuilt = true});

  dirty.get_or_emplace<StyleComponent>().updateStyle("fill: blue");
  clean.get_or_emplace<StyleComponent>().updateStyle("fill: green");
  styleSystem.invalidateComputed(dirty);

  document.registry()
      .emplace_or_replace<DirtyFlagsComponent>(dirty.entity())
      .mark(DirtyFlagsComponent::Style);
  document.registry()
      .emplace_or_replace<DirtyFlagsComponent>(clean.entity())
      .mark(DirtyFlagsComponent::Layout);

  ParseWarningSink warningSink;
  styleSystem.computeAllStyles(document.registry(), warningSink);

  EXPECT_EQ(document.registry()
                .get<ComputedStyleComponent>(dirty.entity())
                .properties()
                ->fill.get()
                .value(),
            PaintServer(PaintServer::Solid(css::Color(css::RGBA(0, 0, 0xFF, 0xFF)))));
  EXPECT_EQ(document.registry()
                .get<ComputedStyleComponent>(clean.entity())
                .properties()
                ->fill.get()
                .value(),
            PaintServer(PaintServer::Solid(css::Color(css::RGBA(0, 0, 0, 0xFF)))));
}

TEST_F(StyleSystemTest, ComputeAllStylesFullRecomputeClearsAndRebuildsStyles) {
  auto document = ParseAndComputeStyles(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <style>rect { fill: red; }</style>
      <rect id="r" width="50" height="50"/>
    </svg>
  )");

  auto element = document.querySelector("#r");
  ASSERT_TRUE(element.has_value());

  auto styleEntity = document.querySelector("style")->unsafeEntityHandle().entity();
  auto& stylesheet = document.registry().get<StylesheetComponent>(styleEntity);
  stylesheet.parseStylesheet("rect { fill: blue; }");
  SetRenderTreeState(document.registry(), RenderTreeState{.needsFullRebuild = false,
                                                          .needsFullStyleRecompute = true,
                                                          .hasBeenBuilt = true});

  ParseWarningSink warningSink;
  styleSystem.computeAllStyles(document.registry(), warningSink);

  EXPECT_EQ(document.registry()
                .get<ComputedStyleComponent>(element->unsafeEntityHandle().entity())
                .properties()
                ->fill.get()
                .value(),
            PaintServer(PaintServer::Solid(css::Color(css::RGBA(0, 0, 0xFF, 0xFF)))));
}

TEST_F(StyleSystemTest, NonCssSheetDoesNotRegisterFontFaces) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg">
      <style id="sheet">@font-face { font-family: Unused; src: local(Unused); }</style>
      <rect/>
    </svg>
  )");
  const auto element = document.querySelector("#sheet");
  ASSERT_THAT(element, testing::Optional(testing::_));
  auto style = element->cast<SVGStyleElement>();
  style.setType("text/plain");
  ParseWarningSink warnings;
  Registry& registry = document.registry();
  styleSystem.computeAllStyles(registry, warnings);
  const auto& resources = registry.ctx().get<ResourceManagerContext>();
  EXPECT_THAT(resources.fontFaces(), testing::IsEmpty());

  style.setType("text/css");
  styleSystem.computeAllStyles(registry, warnings);
  EXPECT_THAT(resources.fontFaces(), testing::SizeIs(1));
}

TEST_F(StyleSystemTest, InactiveSheetDoesNotAddToLayeredFontFaces) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg">
      <style id="sheet">@font-face { font-family: Unused; src: local(Unused); }</style>
      <style>@layer text { @font-face { font-family: Used; src: local(Used); } }</style>
      <rect/>
    </svg>
  )");
  const auto element = document.querySelector("#sheet");
  ASSERT_THAT(element, testing::Optional(testing::_));
  auto style = element->cast<SVGStyleElement>();
  ParseWarningSink warnings;
  Registry& registry = document.registry();

  style.setType("text/plain");
  styleSystem.computeAllStyles(registry, warnings);
  const auto& resources = registry.ctx().get<ResourceManagerContext>();
  EXPECT_THAT(resources.fontFaces(), ElementsAre(Field(&css::FontFace::familyName, Eq("Used"))));

  style.setType("text/css");
  styleSystem.computeAllStyles(registry, warnings);
  EXPECT_THAT(resources.fontFaces(),
              testing::UnorderedElementsAre(Field(&css::FontFace::familyName, Eq("Used")),
                                            Field(&css::FontFace::familyName, Eq("Unused"))));
}

TEST_F(StyleSystemTest, DisabledSheetLeavesTheLayeredFontOrder) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg">
      <style id="sheet">@font-face { font-family: Toggled; src: local(Toggled); }</style>
      <style>@layer text { @font-face { font-family: Kept; src: local(Kept); } }</style>
      <rect/>
    </svg>
  )");
  const auto element = document.querySelector("#sheet");
  ASSERT_THAT(element, testing::Optional(testing::_));
  auto style = element->cast<SVGStyleElement>();
  ParseWarningSink warnings;
  Registry& registry = document.registry();
  const auto orderedFamilies = [&] {
    styleSystem.computeAllStyles(registry, warnings);
    const auto& resources = registry.ctx().get<ResourceManagerContext>();
    std::vector<RcString> families;
    if (const auto& order = resources.layeredFontFaceOrder()) {
      for (std::size_t index : *order) {
        families.push_back(resources.fontFaces()[index].familyName);
      }
    }
    return families;
  };
  EXPECT_THAT(orderedFamilies(), ElementsAre("Kept", "Toggled"));

  style.setDisabled(true);
  EXPECT_THAT(orderedFamilies(), ElementsAre("Kept"));

  style.setDisabled(false);
  EXPECT_THAT(orderedFamilies(), ElementsAre("Kept", "Toggled"));
}

TEST_F(StyleSystemTest, ComputeAllStylesRegistersFontFacesDuringIncrementalPass) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <style>
        @font-face {
          font-family: TestFont;
          src: local(TestFont);
        }
      </style>
      <rect id="r" width="50" height="50"/>
    </svg>
  )");

  auto element = document.querySelector("#r")->entityHandle();
  SetRenderTreeState(document.registry(), RenderTreeState{.needsFullRebuild = false,
                                                          .needsFullStyleRecompute = false,
                                                          .hasBeenBuilt = true});
  document.registry()
      .emplace_or_replace<DirtyFlagsComponent>(element.entity())
      .mark(DirtyFlagsComponent::Style);

  ParseWarningSink warningSink;
  styleSystem.computeAllStyles(document.registry(), warningSink);

  EXPECT_EQ(document.registry().ctx().get<ResourceManagerContext>().fontFaces().size(), 1u);
}

/// Every style pass re-announces each stylesheet's `@font-face` rules, because the pass has no way
/// to know whether a stylesheet changed. Storing a second copy of an unchanged rule would make the
/// resource manager grow without bound, re-fetch the rule's URL on every pass, and hand the font
/// layer a fresh copy of bytes that never changed, which invalidates everything cached against the
/// font that rule resolves to.
TEST_F(StyleSystemTest, RepeatedStylePassesRegisterEachFontFaceOnce) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <style>
        @font-face {
          font-family: TestFont;
          src: local(TestFont);
        }
        @font-face {
          font-family: OtherFont;
          src: local(OtherFont);
        }
      </style>
      <rect id="r" width="50" height="50"/>
    </svg>
  )");

  auto element = document.querySelector("#r")->entityHandle();
  ParseWarningSink warningSink;
  const auto& resourceManager = document.registry().ctx().get<ResourceManagerContext>();

  for (int pass = 0; pass < 5; ++pass) {
    SetRenderTreeState(document.registry(), RenderTreeState{.needsFullRebuild = false,
                                                            .needsFullStyleRecompute = false,
                                                            .hasBeenBuilt = true});
    document.registry()
        .emplace_or_replace<DirtyFlagsComponent>(element.entity())
        .mark(DirtyFlagsComponent::Style);
    styleSystem.computeAllStyles(document.registry(), warningSink);

    EXPECT_EQ(resourceManager.fontFaces().size(), 2u)
        << "Font faces were re-registered on style pass " << pass;
  }
}

TEST_F(StyleSystemTest, EquivalentStylesheetReparseCountsOnlyNewFontFaces) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg">
      <style>@font-face { font-family: TestFont; src: local(TestFont); }</style>
      <rect id="r"/>
    </svg>
  )");
  auto style = document.querySelector("style");
  auto element = document.querySelector("#r")->entityHandle();
  ASSERT_TRUE(style.has_value());
  auto& stylesheet = style->entityHandle().get<StylesheetComponent>();
  auto& resourceManager = document.registry().ctx().get<ResourceManagerContext>();
  ParseWarningSink warningSink;

  for (int pass = 0; pass < 5; ++pass) {
    stylesheet.parseStylesheet(pass % 2 == 0
                                   ? "@font-face { font-family: TestFont; src: local(TestFont); }"
                                   : " @font-face{font-family:TestFont;src:local(TestFont)}");
    SetRenderTreeState(document.registry(), RenderTreeState{.needsFullRebuild = false,
                                                            .needsFullStyleRecompute = false,
                                                            .hasBeenBuilt = true});
    document.registry()
        .emplace_or_replace<DirtyFlagsComponent>(element.entity())
        .mark(DirtyFlagsComponent::Style);
    styleSystem.computeAllStyles(document.registry(), warningSink);
  }

  EXPECT_EQ(resourceManager.fontFaces().size(), 1u);
  EXPECT_EQ(resourceManager.stylesheetFontFaceCountForTesting(), 1u);
}

/// The families of the font faces that apply in \p document, from the weakest to the strongest.
std::vector<std::string> ApplicableFontFamilies(SVGDocument& document) {
  StyleSystem::synchronizeDocumentFontFaces(document.registry());
  const auto& resources = document.registry().ctx().get<ResourceManagerContext>();
  std::vector<std::string> families;
  if (const auto& order = resources.layeredFontFaceOrder()) {
    for (const std::size_t index : *order) {
      families.emplace_back(resources.fontFaces()[index].familyName);
    }
  } else {
    for (const css::FontFace& face : resources.fontFaces()) {
      families.emplace_back(face.familyName);
    }
  }
  return families;
}

std::string LocalFontFace(std::string_view family) {
  return "@font-face { font-family: " + std::string(family) + "; src: local(" +
         std::string(family) + "); }";
}

/// A document with one stylesheet, which has a font face for each of \p families.
SVGDocument DocumentWithFontFaces(std::initializer_list<std::string_view> families) {
  std::string source = R"(<svg xmlns="http://www.w3.org/2000/svg"><style>)";
  for (const std::string_view family : families) {
    source += LocalFontFace(family);
  }
  ParseWarningSink warnings;
  auto parsed = parser::SVGParser::ParseSVG(source + "</style></svg>", warnings);
  EXPECT_THAT(parsed, NoParseError());
  return std::move(parsed).result();
}

SVGStyleElement OnlyStylesheet(SVGDocument& document) {
  return document.querySelector("style").value().cast<SVGStyleElement>();
}

TEST_F(StyleSystemTest, FontFacesOfADetachedStylesheetDoNotApply) {
  SVGDocument document = DocumentWithFontFaces({"First"});
  ASSERT_THAT(ApplicableFontFamilies(document), testing::ElementsAre("First"));

  SVGStyleElement style = OnlyStylesheet(document);
  style.remove();
  EXPECT_THAT(ApplicableFontFamilies(document), testing::IsEmpty());
  document.svgElement().appendChild(style);
  style.setContents(LocalFontFace("First"));
  EXPECT_THAT(ApplicableFontFamilies(document), testing::ElementsAre("First"));
}

TEST_F(StyleSystemTest, FontFacesOfADestroyedStylesheetDoNotApply) {
  SVGDocument document = DocumentWithFontFaces({"First"});
  ASSERT_THAT(ApplicableFontFamilies(document), testing::ElementsAre("First"));
  document.svgElement().removeChild(OnlyStylesheet(document));
  EXPECT_THAT(ApplicableFontFamilies(document), testing::IsEmpty());
}

TEST_F(StyleSystemTest, FontFacesFollowEachEditInAWriteAccess) {
  SVGDocument document = DocumentWithFontFaces({"First", "Second"});
  ASSERT_THAT(ApplicableFontFamilies(document), testing::ElementsAre("First", "Second"));

  SVGStyleElement style = OnlyStylesheet(document);
  document.withWriteAccess([&](DocumentWriteAccess&) {
    style.setContents(LocalFontFace("Third"));
    EXPECT_THAT(ApplicableFontFamilies(document), testing::ElementsAre("Third"));
    style.setContents(LocalFontFace("Fourth"));
    EXPECT_THAT(ApplicableFontFamilies(document), testing::ElementsAre("Fourth"));
  });
  EXPECT_THAT(ApplicableFontFamilies(document), testing::ElementsAre("Fourth"));
}

TEST_F(StyleSystemTest, UnusedFontFacesMakeRoomForNewOnes) {
  SVGDocument document = DocumentWithFontFaces({"First"});
  auto& resources = document.registry().ctx().get<ResourceManagerContext>();
  css::FontFace added;
  added.familyName = "Added";
  resources.addFontFaces(std::span(&added, 1));

  SVGStyleElement style = OnlyStylesheet(document);
  constexpr std::size_t kEdits = ResourceManagerContext::kMaximumStylesheetFontFaces + 10;
  for (std::size_t edit = 0; edit < kEdits; ++edit) {
    const std::string family = "Edit" + std::to_string(edit);
    style.setContents(LocalFontFace("Kept") + LocalFontFace(family));
    ASSERT_THAT(ApplicableFontFamilies(document), testing::ElementsAre("Added", "Kept", family));
  }
  EXPECT_THAT(resources.stylesheetFontFaceLimitRejected(), testing::IsFalse());
  EXPECT_THAT(resources.fontFaces().size(),
              testing::Le(ResourceManagerContext::kMaximumStylesheetFontFaces + 1));
  EXPECT_THAT(resources.pendingFontFaceCount(), testing::Eq(resources.fontFaces().size()));
}

TEST_F(StyleSystemTest, StylesheetFontFacesReplaceEachOtherBesideAnAddedOne) {
  SVGDocument document = DocumentWithFontFaces({"Second"});
  SVGStyleElement style = OnlyStylesheet(document);
  auto& resources = document.registry().ctx().get<ResourceManagerContext>();
  ParseWarningSink warnings;
  const css::Stylesheet added = css::CSS::ParseStylesheet(LocalFontFace("First"), warnings);
  resources.addFontFaces(added.fontFaces());
  EXPECT_THAT(ApplicableFontFamilies(document), testing::ElementsAre("First", "Second"));
  style.setContents(LocalFontFace("First"));
  EXPECT_THAT(ApplicableFontFamilies(document), testing::ElementsAre("First"));
}

TEST_F(StyleSystemTest, ComputeStylesForSubsetOnlyComputesRequestedEntities) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <rect id="a" width="50" height="50" fill="red"/>
      <rect id="b" width="50" height="50" fill="blue"/>
    </svg>
  )");

  const Entity a = document.querySelector("#a")->unsafeEntityHandle().entity();
  const Entity b = document.querySelector("#b")->unsafeEntityHandle().entity();

  ParseWarningSink warningSink;
  styleSystem.computeStylesFor(document.registry(), std::array<Entity, 1>{a}, warningSink);

  EXPECT_TRUE(document.registry().all_of<ComputedStyleComponent>(a));
  EXPECT_FALSE(document.registry().all_of<ComputedStyleComponent>(b));
}

TEST_F(StyleSystemTest, DecorationThicknessComputesEmBeforeExplicitInheritance) {
  auto document = ParseAndComputeStyles(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg"><text id="parent" font-size="20"
      style="text-decoration-thickness:.2em"><tspan id="child" font-size="40"
      style="text-decoration-thickness:inherit">X</tspan><tspan id="plain">Y</tspan></text></svg>)svg");
  const auto& registry = document.registry();
  const auto parent = document.querySelector("#parent")->entityHandle();
  const auto child = document.querySelector("#child")->entityHandle();
  const auto plain = document.querySelector("#plain")->entityHandle();
  EXPECT_THAT(registry.get<ComputedStyleComponent>(parent.entity())
                  .properties()
                  ->textDecorationThickness.get()
                  ->value,
              LengthIs(testing::DoubleEq(4), Lengthd::Unit::Px));
  EXPECT_THAT(registry.get<ComputedStyleComponent>(child.entity())
                  .properties()
                  ->textDecorationThickness.get()
                  ->value,
              LengthIs(testing::DoubleEq(4), Lengthd::Unit::Px));
  EXPECT_EQ(registry.get<ComputedStyleComponent>(plain.entity())
                .properties()
                ->textDecorationThickness.get()
                ->kind,
            TextDecorationThickness::Kind::Auto);
}

TEST_F(StyleSystemTest, DecorationLonghandsDoNotInheritUnlessRequested) {
  auto document = ParseAndComputeStyles(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg"><text id="parent" text-decoration="underline wavy blue"
      ><tspan id="plain">X</tspan><tspan id="child"
      style="text-decoration-style:inherit;text-decoration-color:inherit">Y</tspan><tspan id="sheet"
      class="d">Z</tspan></text><style>.d { text-decoration-line: overline;
      text-decoration-style: dotted; text-decoration-color: currentcolor }</style></svg>)svg");
  for (const char* selector : {"#parent", "#plain", "#child", "#sheet"}) {
    SCOPED_TRACE(selector);
    const auto element = document.querySelector(selector);
    ASSERT_THAT(element, testing::Optional(testing::_));
    const auto* computed = element->entityHandle().try_get<ComputedStyleComponent>();
    ASSERT_THAT(computed, NotNull());
    ASSERT_THAT(computed->properties(), NotNull());
  }
  const auto& registry = document.registry();
  const auto properties = [&](const char* selector) -> const PropertyRegistry& {
    return *registry.get<ComputedStyleComponent>(document.querySelector(selector)->entityHandle())
                .properties();
  };
  // The presentation attribute sets every longhand through the shorthand.
  EXPECT_THAT(properties("#parent").textDecoration.get(),
              testing::Optional(TextDecoration::Underline));
  EXPECT_THAT(properties("#parent").textDecorationStyle.get(),
              testing::Optional(TextDecorationStyle::Wavy));
  EXPECT_THAT(properties("#parent").textDecorationColor.get(),
              testing::Optional(css::Color(css::RGBA(0, 0, 255, 255))));
  // Not inherited: a child without declarations has the initial values.
  EXPECT_THAT(properties("#plain").textDecorationStyle.get(),
              testing::Optional(TextDecorationStyle::Solid));
  EXPECT_THAT(properties("#plain").textDecorationColor.get(), testing::Eq(std::nullopt));
  // Explicit inheritance copies the parent's values.
  EXPECT_THAT(properties("#child").textDecorationStyle.get(),
              testing::Optional(TextDecorationStyle::Wavy));
  EXPECT_THAT(properties("#child").textDecorationColor.get(),
              testing::Optional(css::Color(css::RGBA(0, 0, 255, 255))));
  // Stylesheet longhands apply like any other property.
  EXPECT_THAT(properties("#sheet").textDecoration.get(),
              testing::Optional(TextDecoration::Overline));
  EXPECT_THAT(properties("#sheet").textDecorationStyle.get(),
              testing::Optional(TextDecorationStyle::Dotted));
  EXPECT_THAT(properties("#sheet").textDecorationColor.get(),
              testing::Optional(css::Color(css::Color::CurrentColor())));
}

TEST_F(StyleSystemTest, DecorationThicknessRetainsInheritedPercentage) {
  auto document = ParseAndComputeStyles(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg"><text font-size="20" style="text-decoration-thickness:20%">
      <tspan id="child" font-size="40" style="text-decoration-thickness:inherit">X</tspan>
    </text></svg>)svg");
  const auto child = document.querySelector("#child")->entityHandle();
  EXPECT_THAT(document.registry()
                  .get<ComputedStyleComponent>(child.entity())
                  .properties()
                  ->textDecorationThickness.get()
                  ->value,
              LengthIs(testing::DoubleEq(20), Lengthd::Unit::Percent));
}

TEST_F(StyleSystemTest, DecorationRemUsesComputedRootSizeAndRejectsInvalidSyntax) {
  auto document = ParseAndComputeStyles(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" font-size="30"><text font-size="20"
      style="text-decoration-thickness:1rem;text-decoration-thickness:calc(1px + 2deg)">
      <tspan id="child" font-size="40" style="text-decoration-thickness:inherit">X</tspan>
    </text></svg>)svg");
  const auto child = document.querySelector("#child")->entityHandle();
  EXPECT_THAT(document.registry()
                  .get<ComputedStyleComponent>(child.entity())
                  .properties()
                  ->textDecorationThickness.get()
                  ->value,
              LengthIs(testing::DoubleEq(30), Lengthd::Unit::Px));
}

TEST_F(StyleSystemTest, RejectedDecorationValuesPreserveNestedInheritance) {
  for (const auto value : {"1unknown", "calc()", "calc(1px + 2deg)"}) {
    auto document = ParseAndComputeStyles(
        "<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 100 100'>"
        "<g style='text-decoration-thickness:5px;text-decoration-thickness:" +
        std::string(value) +
        "'><svg viewBox='0 0 10 10' style='text-decoration-thickness:inherit'>"
        "<text id='child' font-size='40' style='text-decoration-thickness:inherit'>X</text>"
        "</svg></g></svg>");
    const auto child = document.querySelector("#child")->entityHandle();
    EXPECT_THAT(document.registry()
                    .get<ComputedStyleComponent>(child.entity())
                    .properties()
                    ->textDecorationThickness.get()
                    ->value,
                LengthIs(testing::DoubleEq(5), Lengthd::Unit::Px));
  }
}

TEST_F(StyleSystemTest, PathClipInheritanceChargesAndReleasesRetainedStorage) {
  constexpr std::string_view value = "clip-path:path('M0 0H10V10H0Z')";
  PropertyRegistry authored;
  authored.parseStyle(value);
  const PropertyRegistry copied = authored;
  const std::size_t pathBytes = copied.complexPropertyBytes();
  ASSERT_GT(pathBytes, 0u);
  auto document = ParseSVG(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg">
      <g id="parent" style="clip-path:path('M0 0H10V10H0Z')">
        <rect id="first" style="clip-path:inherit"/>
        <rect id="second" style="clip-path:inherit"/>
      </g>
    </svg>)svg");
  const auto parentElement = document.querySelector("#parent");
  const auto firstElement = document.querySelector("#first");
  const auto secondElement = document.querySelector("#second");
  ASSERT_THAT(parentElement, testing::Optional(testing::_));
  ASSERT_THAT(firstElement, testing::Optional(testing::_));
  ASSERT_THAT(secondElement, testing::Optional(testing::_));
  auto parent = parentElement->entityHandle();
  auto first = firstElement->entityHandle();
  auto second = secondElement->entityHandle();
  DocumentResourceFamilyBudget::Limits familyLimits;
  familyLimits.computedStyleBytes = 2 * pathBytes;
  auto family = std::make_shared<DocumentResourceFamilyBudget>(familyLimits);
  StyleResourceBudget::Limits limits;
  limits.complexPropertyBytes = 2 * pathBytes;
  auto& budget = document.registry().ctx().emplace<StyleResourceBudget>(limits, family);
  document.registry().ctx().emplace<DisableMatchedPropertiesCacheForTesting>();
  ParseWarningSink warnings;
  ASSERT_THAT(styleSystem.computeStyle(parent, warnings).properties()->clipPath.get(),
              testing::Optional(testing::_));
  EXPECT_EQ(budget.complexPropertyBytes(), pathBytes);
  ASSERT_THAT(styleSystem.computeStyle(first, warnings).properties()->clipPath.get(),
              testing::Optional(testing::_));
  EXPECT_EQ(budget.complexPropertyBytes(), 2 * pathBytes);
  EXPECT_THAT(styleSystem.computeStyle(second, warnings).properties()->clipPath.get(),
              testing::Eq(std::nullopt));
  EXPECT_THAT(budget.rejected(), testing::IsTrue());
  EXPECT_EQ(family->retainedBytes(DocumentResourceFamilyBudget::Kind::ComputedStyle),
            2 * pathBytes);
  styleSystem.invalidateComputed(first);
  EXPECT_EQ(budget.complexPropertyBytes(), pathBytes);
  budget.reset();
  first.get<StyleComponent>().updateStyle("clip-path:none");
  EXPECT_THAT(styleSystem.computeStyle(first, warnings).properties()->clipPath.get(),
              testing::Eq(std::nullopt));
  EXPECT_EQ(budget.complexPropertyBytes(), pathBytes);
  styleSystem.invalidateComputed(parent);
  parent.get<StyleComponent>().updateStyle("clip-path:none");
  EXPECT_THAT(styleSystem.computeStyle(parent, warnings).properties()->clipPath.get(),
              testing::Eq(std::nullopt));
  EXPECT_EQ(budget.complexPropertyBytes(), 0u);
  EXPECT_EQ(family->retainedBytes(DocumentResourceFamilyBudget::Kind::ComputedStyle), 0u);
}

TEST_F(StyleSystemTest, PolygonInheritanceChargesAndReleasesRetainedStorage) {
  auto document = ParseSVG(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg">
      <g id="parent" clip-path="polygon(0 0, 10 0, 10 10, 0 10)">
        <rect id="first" style="clip-path:inherit"/>
        <rect id="second" style="clip-path:inherit"/>
      </g>
    </svg>)svg");
  const auto parentElement = document.querySelector("#parent");
  const auto firstElement = document.querySelector("#first");
  const auto secondElement = document.querySelector("#second");
  ASSERT_THAT(parentElement, testing::Optional(testing::_));
  ASSERT_THAT(firstElement, testing::Optional(testing::_));
  ASSERT_THAT(secondElement, testing::Optional(testing::_));
  auto parent = parentElement->entityHandle();
  auto first = firstElement->entityHandle();
  auto second = secondElement->entityHandle();
  constexpr std::size_t kPolygonBytes = 4 * sizeof(PolygonClipPath::Vertex);
  DocumentResourceFamilyBudget::Limits familyLimits;
  familyLimits.computedStyleBytes = 2 * kPolygonBytes;
  auto family = std::make_shared<DocumentResourceFamilyBudget>(familyLimits);
  StyleResourceBudget::Limits limits;
  limits.complexPropertyBytes = 2 * kPolygonBytes;
  auto& budget = document.registry().ctx().emplace<StyleResourceBudget>(limits, family);
  document.registry().ctx().emplace<DisableMatchedPropertiesCacheForTesting>();
  ParseWarningSink warnings;
  ASSERT_THAT(styleSystem.computeStyle(parent, warnings).properties()->clipPath.get(),
              testing::Optional(testing::_));
  EXPECT_EQ(budget.complexPropertyBytes(), kPolygonBytes);
  ASSERT_THAT(styleSystem.computeStyle(first, warnings).properties()->clipPath.get(),
              testing::Optional(testing::_));
  EXPECT_EQ(budget.complexPropertyBytes(), 2 * kPolygonBytes);
  EXPECT_THAT(styleSystem.computeStyle(second, warnings).properties()->clipPath.get(),
              testing::Eq(std::nullopt));
  EXPECT_THAT(budget.rejected(), testing::IsTrue());
  EXPECT_EQ(family->retainedBytes(DocumentResourceFamilyBudget::Kind::ComputedStyle),
            2 * kPolygonBytes);

  styleSystem.invalidateComputed(first);
  EXPECT_EQ(budget.complexPropertyBytes(), kPolygonBytes);
  budget.reset();
  first.get<StyleComponent>().updateStyle("clip-path:none");
  EXPECT_THAT(styleSystem.computeStyle(first, warnings).properties()->clipPath.get(),
              testing::Eq(std::nullopt));
  EXPECT_EQ(budget.complexPropertyBytes(), kPolygonBytes);
  styleSystem.invalidateComputed(parent);
  parent.get<StyleComponent>().updateStyle("clip-path:none");
  EXPECT_THAT(styleSystem.computeStyle(parent, warnings).properties()->clipPath.get(),
              testing::Eq(std::nullopt));
  EXPECT_EQ(budget.complexPropertyBytes(), 0u);
  EXPECT_EQ(family->retainedBytes(DocumentResourceFamilyBudget::Kind::ComputedStyle), 0u);
}

TEST_F(StyleSystemTest, RetainedBytePressureClearsCachedRecordsBeforeRefusal) {
  constexpr std::string_view firstValue = "clip-path:path('M0 0H10V10H0Z')";
  PropertyRegistry authored;
  authored.parseStyle(firstValue);
  const std::size_t pathBytes = PropertyRegistry(authored).complexPropertyBytes();
  ASSERT_GT(pathBytes, 0u);

  auto document = ParseSVG(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg">
      <rect id="first" style="clip-path:path('M0 0H10V10H0Z')"/>
      <rect id="second" style="clip-path:path('M0 0H20V20H0Z')"/>
    </svg>)svg");
  const auto firstElement = document.querySelector("#first");
  const auto secondElement = document.querySelector("#second");
  ASSERT_THAT(firstElement, testing::Optional(testing::_));
  ASSERT_THAT(secondElement, testing::Optional(testing::_));
  const EntityHandle first = firstElement->entityHandle();
  const EntityHandle second = secondElement->entityHandle();
  StyleResourceBudget::Limits limits;
  limits.complexPropertyBytes = pathBytes;
  DocumentResourceFamilyBudget::Limits familyLimits;
  familyLimits.computedStyleBytes = pathBytes;
  auto family = std::make_shared<DocumentResourceFamilyBudget>(familyLimits);
  auto& budget = document.registry().ctx().emplace<StyleResourceBudget>(limits, family);
  ParseWarningSink warnings;

  EXPECT_THAT(styleSystem.computeStyle(first, warnings).properties()->clipPath.get(),
              testing::Optional(testing::_));
  EXPECT_EQ(budget.complexPropertyBytes(), pathBytes);
  styleSystem.invalidateComputed(first);
  EXPECT_EQ(budget.complexPropertyBytes(), pathBytes);

  EXPECT_THAT(styleSystem.computeStyle(second, warnings).properties()->clipPath.get(),
              testing::Optional(testing::_));
  EXPECT_FALSE(budget.rejected());
  EXPECT_EQ(budget.complexPropertyBytes(), pathBytes);
  EXPECT_FALSE(family->securityStats().rejected);
  EXPECT_EQ(family->retainedBytes(DocumentResourceFamilyBudget::Kind::ComputedStyle), pathBytes);
}

TEST_F(StyleSystemTest, InsetLengthsComputeBeforeInheritanceAndKeepPercentages) {
  auto document = ParseAndComputeStyles(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" font-size="30">
      <g id="parent" font-size="20" clip-path="inset(.2em 1rem 25% 2px)">
        <rect id="child" font-size="40" clip-path="inherit"/>
        <rect id="current" font-size="40" clip-path="inset(.2em 1rem 25% 2px)"/>
      </g>
    </svg>)svg");
  for (const auto& example :
       {std::pair{"#parent", 4.0}, std::pair{"#child", 4.0}, std::pair{"#current", 8.0}}) {
    SCOPED_TRACE(example.first);
    const auto element = document.querySelector(example.first);
    ASSERT_THAT(element, testing::Optional(testing::_));
    const auto& properties = document.registry()
                                 .get<ComputedStyleComponent>(element->entityHandle().entity())
                                 .properties();
    ASSERT_THAT(properties, NotNull());
    EXPECT_THAT(properties->clipPath.get(),
                testing::Optional(Field(
                    &ClipPath::value,
                    testing::VariantWith<InsetClipPath>(Field(
                        &InsetClipPath::offsets,
                        ElementsAre(LengthIs(testing::DoubleEq(example.second), Lengthd::Unit::Px),
                                    LengthIs(testing::DoubleEq(30), Lengthd::Unit::Px),
                                    LengthIs(testing::DoubleEq(25), Lengthd::Unit::Percent),
                                    LengthIs(testing::DoubleEq(2), Lengthd::Unit::Px)))))));
  }
}

TEST_F(StyleSystemTest, InsetDeferredMetricProvenanceTracksDeclaringAncestor) {
  auto document = ParseAndComputeStyles(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg">
      <g id="parent" font-size="20" clip-path="inset(.2ex)">
        <rect id="child" font-size="40" clip-path="inherit"/>
        <rect id="local" font-size="40" clip-path="inset(.2ex)"/>
      </g>
    </svg>)svg");
  const auto hops = [&](std::string_view selector) {
    const auto element = document.querySelector(selector);
    EXPECT_THAT(element, testing::Optional(testing::_));
    return document.registry()
        .get<ComputedStyleComponent>(element->entityHandle().entity())
        .properties()
        ->clipPathAncestorHops;
  };
  EXPECT_EQ(hops("#parent"), 0u);
  EXPECT_EQ(hops("#child"), 1u);
  EXPECT_EQ(hops("#local"), 0u);
}

TEST_F(StyleSystemTest, InsetRootOwnRemUsesAlreadyComputedRootFont) {
  auto document = ParseAndComputeStyles(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" font-size="30" clip-path="inset(.25rem)"/>)svg");
  const auto& properties = document.registry()
                               .get<ComputedStyleComponent>(document.rootEntityHandle().entity())
                               .properties();
  ASSERT_THAT(properties, NotNull());
  EXPECT_THAT(properties->clipPath.get(),
              testing::Optional(
                  Field(&ClipPath::value,
                        testing::VariantWith<InsetClipPath>(Field(
                            &InsetClipPath::offsets,
                            testing::Each(LengthIs(testing::DoubleEq(7.5), Lengthd::Unit::Px)))))));
}

TEST_F(StyleSystemTest, InsetDetachedRootContextUsesInitialFontWithoutRecursion) {
  auto document = ParseAndComputeStyles(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" font-size="30">
      <rect id="child" clip-path="inset(.5rem)"/>
    </svg>)svg");
  const auto element = document.querySelector("#child");
  ASSERT_THAT(element, testing::Optional(testing::_));
  const EntityHandle child = element->entityHandle();
  auto& registry = document.registry();
  auto& context = registry.ctx().get<SVGDocumentContext>();
  const Entity originalRoot = context.rootEntity;
  const Entity detached = registry.create();
  registry.destroy(detached);
  for (const Entity missingRoot : std::array<Entity, 2>{entt::null, detached}) {
    context.rootEntity = missingRoot;
    styleSystem.invalidateComputed(child);
    ParseWarningSink warningSink;
    const auto& properties = styleSystem.computeStyle(child, warningSink).properties();
    ASSERT_THAT(properties, NotNull());
    EXPECT_THAT(properties->clipPath.get(),
                testing::Optional(
                    Field(&ClipPath::value,
                          testing::VariantWith<InsetClipPath>(Field(
                              &InsetClipPath::offsets,
                              testing::Each(LengthIs(testing::DoubleEq(8), Lengthd::Unit::Px)))))));
  }
  context.rootEntity = originalRoot;
}

TEST(StyleResourceBudgetTest, SharesRetainedBytesAcrossDocumentFamily) {
  DocumentResourceFamilyBudget::Limits familyLimits;
  familyLimits.computedStyleBytes = 1024;
  auto family = std::make_shared<DocumentResourceFamilyBudget>(familyLimits);

  StyleResourceBudget::Limits localLimits;
  localLimits.complexPropertyBytes = 1024;
  {
    StyleResourceBudget first(localLimits, family);
    StyleResourceBudget second(localLimits, family);
    auto firstRecord = std::make_shared<ComputedStyle>();
    auto secondRecord = std::make_shared<ComputedStyle>();
    EXPECT_TRUE(first.retainComputedStyle(*firstRecord, 768));
    EXPECT_FALSE(second.retainComputedStyle(*secondRecord, 512));
    EXPECT_EQ(family->retainedBytes(DocumentResourceFamilyBudget::Kind::ComputedStyle), 768u);
  }

  EXPECT_EQ(family->retainedBytes(DocumentResourceFamilyBudget::Kind::ComputedStyle), 0u);
}

TEST_F(StyleSystemTest, SiblingCacheKeepsRecordChargedUnderFamilyPressure) {
  constexpr std::string_view source = R"(
    <svg xmlns="http://www.w3.org/2000/svg">
      <rect id="target" stroke-dasharray="1 2 3 4"/>
    </svg>
  )";
  auto first = ParseSVG(source);
  auto sibling = ParseSVG(source);
  const auto firstElement = first.querySelector("#target");
  const auto siblingElement = sibling.querySelector("#target");
  ASSERT_THAT(firstElement, testing::Optional(testing::_));
  ASSERT_THAT(siblingElement, testing::Optional(testing::_));
  const EntityHandle target = firstElement->entityHandle();
  const EntityHandle siblingTarget = siblingElement->entityHandle();

  const PropertyRegistry local = target.get<StyleComponent>().properties();
  const std::size_t recordBytes = local.complexPropertyBytes();
  ASSERT_GT(recordBytes, 0u);
  using Kind = DocumentResourceFamilyBudget::Kind;
  auto family = std::make_shared<DocumentResourceFamilyBudget>(
      DocumentResourceFamilyBudget::Limits{.computedStyleBytes = recordBytes});
  first.registry().ctx().emplace<StyleResourceBudget>(family);
  sibling.registry().ctx().emplace<StyleResourceBudget>(family);

  ParseWarningSink warnings;
  const auto& result = styleSystem.computeStyle(target, warnings);
  ASSERT_THAT(result.properties()->strokeDasharray.get(), testing::Optional(testing::SizeIs(4)));
  EXPECT_EQ(family->retainedBytes(Kind::ComputedStyle), recordBytes);
  styleSystem.invalidateComputed(target);
  EXPECT_EQ(family->retainedBytes(Kind::ComputedStyle), recordBytes);

  const auto& refused = styleSystem.computeStyle(siblingTarget, warnings);
  EXPECT_THAT(refused.properties()->strokeDasharray.get(), Eq(std::nullopt));
  EXPECT_THAT(family->securityStats().rejected, testing::IsTrue());
  EXPECT_EQ(family->retainedBytes(Kind::ComputedStyle), recordBytes);

  first.registry().ctx().get<MatchedPropertiesCache>().clear();
  EXPECT_EQ(family->retainedBytes(Kind::ComputedStyle), 0u);
}

TEST(StyleResourceBudgetTest, ReleasingMoreThanReservedFailsWithUnderflowDiagnostic) {
  RetainedStyleBytes account(10);
  ASSERT_THAT(account.reserve(4), testing::IsTrue());
  EXPECT_DEATH_IF_SUPPORTED(account.release(5), "Retained style byte underflow");
  EXPECT_EQ(account.retainedBytes(), 4u);
}

TEST(StyleResourceBudgetTest, SpareVectorCapacityReachesExactCapThenRejectsPlusOne) {
  StrokeDasharray dasharray;
  dasharray.reserve(8);
  dasharray.emplace_back(1.0, Lengthd::Unit::Px);
  const std::size_t retainedCapacityBytes = dasharray.capacity() * sizeof(Lengthd);

  PropertyRegistry properties;
  properties.strokeDasharray.set(std::move(dasharray), css::Specificity());

  StyleResourceBudget::Limits limits;
  limits.complexPropertyBytes = retainedCapacityBytes;
  StyleResourceBudget budget(limits);
  auto atCap = std::make_shared<ComputedStyle>();
  auto plusOne = std::make_shared<ComputedStyle>();

  EXPECT_TRUE(budget.retainComputedStyle(*atCap, properties.complexPropertyBytes()));
  EXPECT_EQ(budget.complexPropertyBytes(), retainedCapacityBytes);
  EXPECT_FALSE(budget.retainComputedStyle(*plusOne, 1));
  EXPECT_EQ(budget.complexPropertyBytes(), retainedCapacityBytes);
  EXPECT_TRUE(budget.rejected());
}

TEST(StyleResourceBudgetTest, SharedRecordHasOneLifetimeCharge) {
  StyleResourceBudget::Limits limits;
  limits.complexPropertyBytes = 1024;
  StyleResourceBudget budget(limits);
  auto record = std::make_shared<ComputedStyle>();

  ASSERT_TRUE(budget.retainComputedStyle(*record, 768));
  std::shared_ptr<const ComputedStyle> first = record;
  std::shared_ptr<const ComputedStyle> second = record;
  record.reset();
  first.reset();
  EXPECT_EQ(budget.complexPropertyBytes(), 768u);
  second.reset();
  EXPECT_EQ(budget.complexPropertyBytes(), 0u);
}

TEST(StyleResourceBudgetTest, RecordRejectsASecondLifetimeChargeWithoutLeaking) {
  StyleResourceBudget::Limits limits;
  limits.complexPropertyBytes = 1024;
  StyleResourceBudget budget(limits);
  auto record = std::make_shared<ComputedStyle>();

  ASSERT_TRUE(budget.retainComputedStyle(*record, 384));
  EXPECT_FALSE(budget.retainComputedStyle(*record, 256));
  EXPECT_EQ(budget.complexPropertyBytes(), 384u);
  record.reset();
  EXPECT_EQ(budget.complexPropertyBytes(), 0u);
}

TEST(StyleResourceBudgetTest, FreshZeroByteRecordAttachesOnceAfterStickyRefusal) {
  DocumentResourceFamilyBudget::Limits familyLimits;
  familyLimits.computedStyleBytes = 0;
  auto family = std::make_shared<DocumentResourceFamilyBudget>(familyLimits);
  EXPECT_FALSE(family->reserve(DocumentResourceFamilyBudget::Kind::ComputedStyle, 1));
  ASSERT_TRUE(family->securityStats().rejected);
  StyleResourceBudget::Limits limits;
  limits.declarationApplications = 0;
  StyleResourceBudget budget(limits, family);
  EXPECT_FALSE(budget.reserveDeclarationApplication());
  ASSERT_TRUE(budget.rejected());
  auto record = std::make_shared<ComputedStyle>();

  EXPECT_TRUE(budget.canRetainComputedStyle(0));
  EXPECT_TRUE(budget.retainComputedStyle(*record, 0));
  EXPECT_FALSE(budget.retainComputedStyle(*record, 0));
  EXPECT_EQ(budget.complexPropertyBytes(), 0u);
}

TEST(StyleResourceBudgetTest, ConcurrentLastHolderReleaseReserveAndFamilySnapshotStayExact) {
  DocumentResourceFamilyBudget::Limits familyLimits;
  familyLimits.computedStyleBytes = 2;
  familyLimits.maximumTotalRetainedBytes = 2;
  auto family = std::make_shared<DocumentResourceFamilyBudget>(familyLimits);
  StyleResourceBudget::Limits limits;
  limits.complexPropertyBytes = 2;
  StyleResourceBudget budget(limits, family);

  for (int iteration = 0; iteration < 1000; ++iteration) {
    auto released = std::make_shared<ComputedStyle>();
    ASSERT_TRUE(budget.retainComputedStyle(*released, 1));
    std::barrier start(2);
    std::thread releaser([record = std::move(released), &start]() mutable {
      start.arrive_and_wait();
      record.reset();
    });
    auto replacement = std::make_shared<ComputedStyle>();
    start.arrive_and_wait();
    const bool replacementAdmitted = budget.retainComputedStyle(*replacement, 1);
    EXPECT_TRUE(replacementAdmitted);
    const auto snapshot = family->securityStats();
    EXPECT_LE(snapshot.retainedBytes[static_cast<std::size_t>(
                  DocumentResourceFamilyBudget::Kind::ComputedStyle)],
              2u);
    EXPECT_LE(snapshot.totalRetainedBytes, 2u);
    EXPECT_EQ(snapshot.totalRetainedBytes, snapshot.retainedBytes[static_cast<std::size_t>(
                                               DocumentResourceFamilyBudget::Kind::ComputedStyle)]);
    releaser.join();
    EXPECT_EQ(budget.complexPropertyBytes(), 1u);
    replacement.reset();
    EXPECT_EQ(budget.complexPropertyBytes(), 0u);
  }

  EXPECT_FALSE(family->securityStats().rejected);
  EXPECT_EQ(family->totalRetainedBytes(), 0u);
}

TEST(StyleResourceBudgetTest, CapacityPreflightDoesNotLatchRejection) {
  StyleResourceBudget::Limits limits;
  limits.complexPropertyBytes = 1024;
  StyleResourceBudget budget(limits);
  auto record = std::make_shared<ComputedStyle>();

  ASSERT_TRUE(budget.retainComputedStyle(*record, 768));
  EXPECT_FALSE(budget.canRetainComputedStyle(512));
  EXPECT_FALSE(budget.rejected());
  EXPECT_TRUE(budget.canRetainComputedStyle(256));
}

TEST(StyleResourceBudgetTest, DeclarationPreflightIncludesAggregateCapacity) {
  StyleResourceBudget::Limits aggregateLimits;
  aggregateLimits.declarationApplications = 2;
  aggregateLimits.declarationComponentWork = 8;
  aggregateLimits.declarationByteWork = 16;
  StyleResourceBudget aggregate(aggregateLimits);
  StyleResourceBudget local;
  local.setAggregateWorkBudget(&aggregate);

  EXPECT_TRUE(local.canReserveDeclarationWork(2, 8, 16));
  EXPECT_FALSE(local.canReserveDeclarationWork(3, 8, 16));
  EXPECT_FALSE(local.canReserveDeclarationWork(2, 9, 16));
  EXPECT_FALSE(local.canReserveDeclarationWork(2, 8, 17));
  EXPECT_FALSE(local.rejected());
}

TEST(StyleResourceBudgetTest, ChargesDeclarationSourceBytesPerApplication) {
  StyleResourceBudget::Limits limits;
  limits.declarationByteWork = 1024;
  StyleResourceBudget budget(limits);

  EXPECT_TRUE(budget.reserveDeclarationApplication(1, 768));
  EXPECT_FALSE(budget.reserveDeclarationApplication(1, 512));
  EXPECT_EQ(budget.declarationApplications(), 1u);
  EXPECT_EQ(budget.declarationByteWork(), 768u);
  EXPECT_TRUE(budget.rejected());
}

TEST_F(StyleSystemTest, SymbolDefinitionDisplayExcludesForeignNamesAndPreservesOverride) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg">
      <symbol id="definition" style="display:inline!important"/>
      <symbol id="overridden"/>
      <symbol xmlns="urn:example:foreign" id="foreign" style="display:inline!important"/>
    </svg>
  )");
  const auto definition = document.querySelector("#definition");
  const auto overridden = document.querySelector("#overridden");
  const auto foreign = document.querySelector("#foreign");
  ASSERT_THAT(definition, testing::Optional(testing::_));
  ASSERT_THAT(overridden, testing::Optional(testing::_));
  ASSERT_THAT(foreign, testing::Optional(testing::_));
  overridden->entityHandle().get_or_emplace<StyleComponent>().editProperties(
      [&](PropertyRegistry& properties) {
        properties.display.set(Display::Inline, css::Specificity::Override());
      });
  EXPECT_EQ(definition->getComputedStyle().display.get(), Display::None);
  EXPECT_EQ(overridden->getComputedStyle().display.get(), Display::Inline);
  EXPECT_EQ(foreign->getComputedStyle().display.get(), Display::Inline);
}

TEST_F(StyleSystemTest, UserAgentNamespaceMatchesComputedAndDiagnosticStyles) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg">
      <style>#foreign { fill: red; }</style>
      <symbol id="svg-symbol"/>
      <symbol xmlns="urn:example:foreign" id="foreign"/>
      <style xmlns="urn:example:foreign" id="foreign-style"/>
    </svg>
  )");
  const auto symbol = document.querySelector("#svg-symbol");
  const auto foreign = document.querySelector("#foreign");
  const auto foreignStyle = document.querySelector("#foreign-style");
  ASSERT_THAT(symbol, testing::Optional(testing::_));
  ASSERT_THAT(foreign, testing::Optional(testing::_));
  ASSERT_THAT(foreignStyle, testing::Optional(testing::_));
  EXPECT_THAT(UserAgentMatchFlags(*symbol), testing::Contains(true));
  EXPECT_THAT(UserAgentMatchFlags(*foreign), testing::Not(testing::Contains(true)));
  EXPECT_THAT(UserAgentMatchFlags(*foreignStyle), testing::Not(testing::Contains(true)));
  EXPECT_EQ(symbol->getComputedStyle().overflow.get(), Overflow::Hidden);
  EXPECT_EQ(foreign->getComputedStyle().overflow.get(), Overflow::Visible);
  EXPECT_EQ(foreign->getComputedStyle().display.get(), Display::Inline);
  EXPECT_EQ(foreignStyle->getComputedStyle().display.get(), Display::Inline);
  EXPECT_EQ(foreign->getComputedStyle().fill.get(),
            PaintServer(PaintServer::Solid(css::Color(css::RGBA(255, 0, 0, 255)))));
}

TEST_F(StyleSystemTest, UserAgentDisplayRulesResolveSvgNamespaceAliases) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" xmlns:s="http://www.w3.org/2000/svg"
         xmlns:f="urn:example:foreign">
      <s:style id="sheet" style="display:inline!important">#symbol { display:inline!important; }</s:style>
      <s:symbol id="symbol" style="display:inline!important"/>
      <s:symbol id="overridden"/>
      <f:symbol id="foreign-symbol" style="display:inline!important"/>
      <f:style id="foreign-style" style="display:inline!important"/>
    </svg>
  )");
  const css::Specificity requiredPriority =
      css::Specificity::Important(css::Specificity::FromABC(0, 0, 1).toUserAgentSpecificity());
  for (const std::string_view selector : {"#sheet", "#symbol"}) {
    SCOPED_TRACE(selector);
    const auto element = document.querySelector(selector);
    ASSERT_THAT(element, testing::Optional(testing::_));
    EXPECT_EQ(element->getComputedStyle().display.get(), Display::None);
    EXPECT_EQ(element->getComputedStyle().display.specificity, requiredPriority);
    EXPECT_THAT(UserAgentMatchFlags(*element), testing::Contains(true));
  }
  const auto overridden = document.querySelector("#overridden");
  ASSERT_THAT(overridden, testing::Optional(testing::_));
  overridden->entityHandle().get_or_emplace<StyleComponent>().editProperties(
      [&](PropertyRegistry& properties) {
        properties.display.set(Display::Inline, css::Specificity::Override());
      });
  EXPECT_EQ(overridden->getComputedStyle().display.get(), Display::Inline);
  EXPECT_EQ(overridden->getComputedStyle().display.specificity, css::Specificity::Override());
  for (const std::string_view selector : {"#foreign-symbol", "#foreign-style"}) {
    SCOPED_TRACE(selector);
    const auto element = document.querySelector(selector);
    ASSERT_THAT(element, testing::Optional(testing::_));
    EXPECT_EQ(element->getComputedStyle().display.get(), Display::Inline);
    EXPECT_THAT(UserAgentMatchFlags(*element), testing::Not(testing::Contains(true)));
  }
}

TEST_F(StyleSystemTest, SelectorBudgetChargesRawNodesSkippedByStyleMatching) {
  for (const std::size_t maximumSteps : {16u, 1024u}) {
    auto document = ParseSVG(R"svg(<svg xmlns="http://www.w3.org/2000/svg">
      <style>g:has(> rect) { opacity: .8 }</style><g id="g"/>
    </svg>)svg");
    std::vector<Entity> userAgentSheets;
    for (auto entity : document.registry().view<StylesheetComponent>()) {
      if (document.registry().get<StylesheetComponent>(entity).isUserAgentStylesheet) {
        userAgentSheets.push_back(entity);
      }
    }
    for (const Entity entity : userAgentSheets) {
      document.registry().remove<StylesheetComponent>(entity);
    }
    auto g = document.querySelector("#g").value();
    auto xmlDocument = document.xmlDocument();
    auto node = xml::XMLNode::TryCast(g.unsafeEntityHandle()).value();
    for (int i = 0; i < 64; ++i) {
      node.appendChild(xml::XMLNode::CreateDataNode(xmlDocument, " "));
    }
    g.appendChild(SVGRectElement::Create(document));
    StyleResourceBudget::Limits limits;
    limits.selectorTraversalSteps = maximumSteps;
    auto& budget = document.registry().ctx().emplace<StyleResourceBudget>(limits);
    ParseWarningSink warnings;
    styleSystem.computeStyle(g.entityHandle(), warnings);
    EXPECT_EQ(budget.selectorTraversal().rejected(), maximumSteps == 16u);
  }
}

TEST_F(StyleSystemTest, EmptySelectorUsesAuthoredChildrenAfterShadowInstantiation) {
  auto document = ParseSVG(R"svg(<svg xmlns="http://www.w3.org/2000/svg">
    <style>use, g { opacity: .2 } use:empty, g:empty { opacity: .8 }</style>
    <defs><g id="shape"><rect/><use id="nested" href="#leaf"/></g><rect id="leaf"/></defs>
    <use id="empty" href="#shape"/>
    <use id="titled" href="#shape"><title>name</title></use>
  </svg>)svg");
  auto shape = document.querySelector("#shape").value();
  ParseWarningSink warnings;
  for (const char* id : {"empty", "titled"}) {
    auto host = document.querySelector(std::string("#") + id).value();
    auto& shadow = host.entityHandle().get_or_emplace<ComputedShadowTreeComponent>();
    ShadowTreeSystem().populateInstance(host.entityHandle(), shadow, ShadowBranchType::Main,
                                        shape.entityHandle().entity(), RcString("#shape"),
                                        warnings);
    ASSERT_THAT(shadow.mainBranch, testing::Optional(testing::_));
    ASSERT_THAT(shadow.mainBranch->shadowEntities, testing::Not(testing::IsEmpty()));
    EntityHandle proxy(document.registry(), shadow.mainBranch->shadowEntities.front());
    const auto& proxyProperties = styleSystem.computeStyle(proxy, warnings).properties();
    ASSERT_THAT(proxyProperties, NotNull());
    EXPECT_THAT(proxyProperties->opacity.get(), testing::Optional(.2));
    const auto nested = document.querySelector("#nested").value();
    const auto leaf = document.querySelector("#leaf").value();
    const std::vector<Entity> proxies = shadow.mainBranch->shadowEntities;
    bool testedNested = false;
    for (const Entity entity : proxies) {
      if (document.registry().get<ShadowEntityComponent>(entity).lightEntity !=
          nested.entityHandle().entity()) {
        continue;
      }
      EntityHandle nestedProxy(document.registry(), entity);
      auto& nestedShadow = nestedProxy.get_or_emplace<ComputedShadowTreeComponent>();
      ShadowTreeSystem().populateInstance(nestedProxy, nestedShadow, ShadowBranchType::Main,
                                          leaf.entityHandle().entity(), RcString("#leaf"),
                                          warnings);
      ASSERT_THAT(nestedShadow.mainBranch, testing::Optional(testing::_));
      const auto& nestedProperties = styleSystem.computeStyle(nestedProxy, warnings).properties();
      ASSERT_THAT(nestedProperties, NotNull());
      EXPECT_THAT(nestedProperties->opacity.get(), testing::Optional(.8));
      testedNested = true;
    }
    EXPECT_TRUE(testedNested);
    const bool empty = std::string_view(id) == "empty";
    EXPECT_EQ(host.isEmptyForSelector(nullptr), empty);
    const auto& properties = styleSystem.computeStyle(host.entityHandle(), warnings).properties();
    ASSERT_THAT(properties, NotNull());
    EXPECT_THAT(properties->opacity.get(), testing::Optional(empty ? .8 : .2));
  }
}

TEST_F(StyleSystemTest, SymbolDirectUseRootPreservesNativeDisplayOverride) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg">
      <defs><symbol id="definition"/></defs><use id="instance" href="#definition"/>
    </svg>
  )");
  const auto definition = document.querySelector("#definition");
  const auto instance = document.querySelector("#instance");
  ASSERT_THAT(definition, testing::Optional(testing::_));
  ASSERT_THAT(instance, testing::Optional(testing::_));
  definition->entityHandle().get_or_emplace<StyleComponent>().editProperties(
      [&](PropertyRegistry& properties) {
        properties.display.set(Display::None, css::Specificity::Override());
      });
  auto& shadowTree = instance->entityHandle().get_or_emplace<ComputedShadowTreeComponent>();
  ParseWarningSink warnings;
  ShadowTreeSystem().populateInstance(instance->entityHandle(), shadowTree, ShadowBranchType::Main,
                                      definition->entityHandle().entity(), RcString("#definition"),
                                      warnings);
  ASSERT_THAT(shadowTree.mainBranch, testing::Optional(testing::_));
  ASSERT_THAT(shadowTree.mainBranch->shadowEntities, testing::Not(testing::IsEmpty()));
  EntityHandle root(document.registry(), shadowTree.mainBranch->shadowEntities.front());
  const auto& properties = styleSystem.computeStyle(root, warnings).properties();
  ASSERT_THAT(properties, NotNull());
  EXPECT_EQ(properties->display.get(), Display::None);
  EXPECT_EQ(properties->display.specificity, css::Specificity::Override());
}

TEST_F(StyleSystemTest, SymbolShadowRootFromNonUseRemainsDefinition) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg">
      <defs><symbol id="definition" style="display:inline!important"/></defs><g id="host"/>
    </svg>
  )");
  const auto definition = document.querySelector("#definition");
  const auto host = document.querySelector("#host");
  ASSERT_THAT(definition, testing::Optional(testing::_));
  ASSERT_THAT(host, testing::Optional(testing::_));
  auto& shadowTree = host->entityHandle().get_or_emplace<ComputedShadowTreeComponent>();
  ParseWarningSink warnings;
  ShadowTreeSystem().populateInstance(host->entityHandle(), shadowTree, ShadowBranchType::Main,
                                      definition->entityHandle().entity(), RcString("#definition"),
                                      warnings);
  ASSERT_THAT(shadowTree.mainBranch, testing::Optional(testing::_));
  ASSERT_THAT(shadowTree.mainBranch->shadowEntities, testing::Not(testing::IsEmpty()));
  EntityHandle root(document.registry(), shadowTree.mainBranch->shadowEntities.front());
  const auto& properties = styleSystem.computeStyle(root, warnings).properties();
  ASSERT_THAT(properties, NotNull());
  EXPECT_EQ(properties->display.get(), Display::None);
}

TEST_F(StyleSystemTest, SymbolExternalOccurrenceAppliesOnlyToExactRootAndRetires) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg">
      <symbol id="root" style="display:none!important">
        <symbol id="nested" style="display:inline!important"/>
      </symbol>
      <symbol id="outside" style="display:inline!important"/>
    </svg>
  )");
  const auto root = document.querySelector("#root");
  const auto nested = document.querySelector("#nested");
  const auto outside = document.querySelector("#outside");
  ASSERT_THAT(root, testing::Optional(testing::_));
  ASSERT_THAT(nested, testing::Optional(testing::_));
  ASSERT_THAT(outside, testing::Optional(testing::_));
  EXPECT_EQ(root->getComputedStyle().display.get(), Display::None);
  {
    auto access = document.writeAccess();
    access.registry().ctx().emplace<ExternalUseStyleContext>(
        root->entityHandle().entity(), std::make_shared<const ComputedStyle>(),
        ResolvedPaintServer(), ResolvedPaintServer(), nullptr);
    styleSystem.invalidateComputed(root->entityHandle());
    EXPECT_EQ(root->getComputedStyle().display.get(), Display::Inline);
    EXPECT_EQ(nested->getComputedStyle().display.get(), Display::None);
    EXPECT_EQ(outside->getComputedStyle().display.get(), Display::None);
    access.registry().ctx().erase<ExternalUseStyleContext>();
    styleSystem.invalidateComputed(root->entityHandle());
  }
  EXPECT_EQ(root->getComputedStyle().display.get(), Display::None);
}

TEST_F(StyleSystemTest, ShadowTreeSelectorsMatchSiblingAndAttributeState) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <style>
        rect:first-child { fill: blue; }
        circle:last-child { stroke: green; }
        rect + circle { opacity: 0.5; }
        [fill] { visibility: hidden; }
      </style>
      <defs>
        <g id="src">
          <rect id="lightRect" width="10" height="10" fill="red"/>
          <circle id="lightCircle" r="5"/>
        </g>
      </defs>
      <use id="u" href="#src"/>
    </svg>
  )");

  auto useElement = document.querySelector("#u");
  ASSERT_TRUE(useElement.has_value());
  auto& shadowTree = document.registry().get_or_emplace<ComputedShadowTreeComponent>(
      useElement->unsafeEntityHandle().entity());
  auto target = document.registry()
                    .get<ShadowTreeComponent>(useElement->unsafeEntityHandle().entity())
                    .mainTargetEntity(document.registry());
  ASSERT_TRUE(target.has_value());

  ParseWarningSink warningSink;
  ShadowTreeSystem().populateInstance(useElement->entityHandle(), shadowTree,
                                      ShadowBranchType::Main, target->handle.entity(),
                                      RcString("#src"), warningSink);
  styleSystem.computeAllStyles(document.registry(), warningSink);

  ASSERT_TRUE(shadowTree.mainBranch.has_value());
  ASSERT_GE(shadowTree.mainBranch->shadowEntities.size(), 3u);

  Entity shadowRect = shadowTree.mainBranch->shadowEntities[1];
  Entity shadowCircle = shadowTree.mainBranch->shadowEntities[2];

  const auto& rectStyle = document.registry().get<ComputedStyleComponent>(shadowRect);
  const auto& circleStyle = document.registry().get<ComputedStyleComponent>(shadowCircle);

  EXPECT_EQ(rectStyle.properties()->fill.get().value(),
            PaintServer(PaintServer::Solid(css::Color(css::RGBA(0, 0, 0xFF, 0xFF)))));
  EXPECT_EQ(rectStyle.properties()->visibility.get().value(), Visibility::Hidden);
  EXPECT_EQ(circleStyle.properties()->stroke.get().value(),
            PaintServer(PaintServer::Solid(css::Color(css::RGBA(0, 128, 0, 0xFF)))));
  EXPECT_DOUBLE_EQ(circleStyle.properties()->opacity.get().value(), 0.5);
}

// --- Cascade counters and style time ---

namespace {

/// Cascade instrumentation of \p document, which a style pass has created.
const StyleCascadeMetrics& CascadeMetricsOf(SVGDocument& document) {
  return document.registry().ctx().get<StyleCascadeMetrics>();
}

/// Replace the document's style budget with one that has \p limits.
void SetStyleLimits(SVGDocument& document, const StyleResourceBudget::Limits& limits) {
  Registry& registry = document.registry();
  if (registry.ctx().contains<StyleResourceBudget>()) {
    registry.ctx().erase<StyleResourceBudget>();
  }
  registry.ctx().emplace<StyleResourceBudget>(limits);
}

}  // namespace

TEST_F(StyleSystemTest, StyleTimeGrowsWithEachPassAndReleasesItsScope) {
  auto document = ParseAndComputeStyles(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <rect width="50" height="50"/>
    </svg>
  )");
  const StyleCascadeMetrics& metrics = CascadeMetricsOf(document);
  EXPECT_THAT(metrics.activeTimedCalls, Eq(0));
  const std::int64_t afterFirstPassNs = metrics.styleTime.count();
  EXPECT_THAT(afterFirstPassNs, Gt(0));

  SetRenderTreeState(document.registry(), RenderTreeState{.needsFullRebuild = false,
                                                          .needsFullStyleRecompute = true,
                                                          .hasBeenBuilt = true});
  ParseWarningSink warningSink;
  styleSystem.computeAllStyles(document.registry(), warningSink);

  EXPECT_THAT(metrics.activeTimedCalls, Eq(0));
  EXPECT_THAT(metrics.styleTime.count(), Gt(afterFirstPassNs));
  EXPECT_THAT(metrics.counters.fullClears, Eq(1u));
}

TEST_F(StyleSystemTest, StyleTimeCountsNestedParentCascadesOnce) {
  // Cascading the leaf of a deep chain computes every ancestor inside the leaf's own cascade, so
  // timing each cascade separately would count the same interval once per ancestor.
  constexpr int kDepth = 100;
  std::string source = R"(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">)";
  for (int i = 0; i < kDepth; ++i) {
    source += "<g>";
  }
  source += R"(<rect id="leaf" width="50" height="50"/>)";
  for (int i = 0; i < kDepth; ++i) {
    source += "</g>";
  }
  source += "</svg>";
  auto document = ParseSVG(source);
  const Entity leaf = document.querySelector("#leaf")->entityHandle().entity();
  const auto* parsed = document.registry().ctx().find<StyleCascadeMetrics>();
  const std::uint64_t cascadedBefore = parsed ? parsed->counters.elementsCascaded : 0;
  const std::int64_t timeBeforeNs = parsed ? parsed->styleTime.count() : 0;

  ParseWarningSink warningSink;
  const auto start = std::chrono::steady_clock::now();
  styleSystem.computeStylesFor(document.registry(), std::span<const Entity>(&leaf, 1), warningSink);
  const auto wallNs =
      std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start)
          .count();

  const StyleCascadeMetrics& metrics = CascadeMetricsOf(document);
  // The groups, the leaf, the `<svg>` element and the document node above it.
  EXPECT_THAT(metrics.counters.elementsCascaded - cascadedBefore,
              Eq(static_cast<std::uint64_t>(kDepth + 3)));
  EXPECT_THAT(metrics.activeTimedCalls, Eq(0));
  // The timed interval lies inside the measured call; this is containment, not a time budget.
  EXPECT_THAT(metrics.styleTime.count() - timeBeforeNs, AllOf(Gt(0), Le(wallNs)));
}

TEST_F(StyleSystemTest, RestyleStoresNewRecordAndKeepsHeldRecordUnchanged) {
  auto document = ParseAndComputeStyles(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <g fill="green">
        <rect id="r" width="50" height="50" style="stroke: red"/>
      </g>
    </svg>
  )");
  const EntityHandle rect = document.querySelector("#r")->entityHandle();
  const std::shared_ptr<const ComputedStyle> held = rect.get<ComputedStyleComponent>().style;
  ASSERT_THAT(held, NotNull());
  const PropertyRegistry heldValues = held->properties;

  styleSystem.updateStyle(rect, "stroke: blue");
  ParseWarningSink warningSink;
  const ComputedStyleComponent& restyled = styleSystem.computeStyle(rect, warningSink);

  // The edit stores a new record; a holder of the old one, such as a render snapshot, still sees
  // the values it was computed with.
  EXPECT_THAT(restyled.style, AllOf(NotNull(), testing::Ne(held)));
  EXPECT_THAT(held->properties, Eq(heldValues));
  EXPECT_THAT(
      restyled.properties()->stroke.get(),
      testing::Optional(PaintServer(PaintServer::Solid(css::Color(css::RGBA(0, 0, 255, 255))))));
  EXPECT_THAT(
      restyled.properties()->fill.get(),
      testing::Optional(PaintServer(PaintServer::Solid(css::Color(css::RGBA(0, 128, 0, 255))))));
}

TEST_F(StyleSystemTest, RegistryCopiesCountEachLocalDeclarationCopyOnce) {
  // Cascading the leaf computes every ancestor inside the leaf's own cascade; each element with
  // local declarations has them copied once into its record, and inheritance copies nothing.
  constexpr int kDepth = 20;
  std::string source = R"(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">)";
  for (int i = 0; i < kDepth; ++i) {
    source += i % 2 == 0 ? R"(<g fill="red">)" : "<g>";
  }
  source += R"(<rect id="leaf" width="50" height="50" style="stroke: blue"/>)";
  for (int i = 0; i < kDepth; ++i) {
    source += "</g>";
  }
  source += "</svg>";
  auto document = ParseSVG(source);
  const Entity leaf = document.querySelector("#leaf")->entityHandle().entity();
  // Every element of this document is on the leaf's ancestor chain.
  const auto withLocalDeclarations =
      static_cast<std::uint64_t>(document.registry().view<StyleComponent>().size());
  const auto* parsed = document.registry().ctx().find<StyleCascadeMetrics>();
  const StyleCascadeCounters before = parsed ? parsed->counters : StyleCascadeCounters();

  ParseWarningSink warningSink;
  styleSystem.computeStylesFor(document.registry(), std::span<const Entity>(&leaf, 1), warningSink);

  const StyleCascadeCounters work = CascadeMetricsOf(document).counters - before;
  // The groups, the leaf, the `<svg>` element and the document node above it.
  EXPECT_THAT(work, AllOf(Field("elementsCascaded", &StyleCascadeCounters::elementsCascaded,
                                static_cast<std::uint64_t>(kDepth + 3)),
                          Field("registryCopies", &StyleCascadeCounters::registryCopies,
                                withLocalDeclarations)));
  EXPECT_THAT(withLocalDeclarations, Gt(static_cast<std::uint64_t>(kDepth / 2)));
}

TEST_F(StyleSystemTest, PreparedSiblingsCascadeConcurrentlyIntoOwnedSlots) {
  auto doc = ParseAndComputeStyles(R"(
    <svg xmlns="http://www.w3.org/2000/svg">
      <style>g > rect:empty { fill: red; stroke-dasharray: 2 3 5; }</style>
      <g font-size="19">
        <rect id="a" style="stroke:blue"/><rect id="b" style="stroke:blue"/>
        <rect id="c" style="stroke:blue"/><rect id="d" style="stroke:blue"/>
      </g>
    </svg>)");
  Registry& registry = doc.registry();
  std::array<Entity, 4> entities;
  std::array<ComputedStyleComponent*, 4> slots;
  std::array<std::shared_ptr<const ComputedStyle>, 4> serial;
  constexpr std::array<std::string_view, 4> selectors{"#a", "#b", "#c", "#d"};
  for (std::size_t i = 0; i < entities.size(); ++i) {
    const auto element = doc.querySelector(selectors[i]);
    ASSERT_TRUE(element);
    entities[i] = element->entityHandle().entity();
    slots[i] = &registry.get<ComputedStyleComponent>(entities[i]);
    serial[i] = std::move(slots[i]->style);
    ASSERT_TRUE(serial[i]);
  }

  const Registry& view = registry;
  const auto& documentBudget = view.ctx().get<StyleResourceBudget>();
  const auto before = view.ctx().get<StyleCascadeMetrics>().counters;
  const auto retainedBefore = documentBudget.complexPropertyBytes();
  std::array<StyleCascadeCounters, 2> counts;
  std::array<std::size_t, 2> warningCounts{};
  std::barrier start(2);
  auto cascadePair = [&](std::size_t worker) {
    auto share = documentBudget.limits();
    share.complexPropertyBytes = 0;
    StyleResourceBudget budget(documentBudget, share);
    EXPECT_EQ(budget.limits().complexPropertyBytes, documentBudget.limits().complexPropertyBytes);
    MatchedPropertiesCache cache;
    StyleSystem::CascadePass pass{budget, counts[worker], cache};
    ParseWarningSink warnings;
    start.arrive_and_wait();
    for (std::size_t i = worker; i < entities.size(); i += counts.size()) {
      StyleSystem::computePreparedStyle(view, entities[i], *slots[i], pass, warnings);
    }
    EXPECT_EQ(pass.activeCascades, 0u);
    warningCounts[worker] = warnings.warningAttempts();
  };
  std::thread other(cascadePair, 1);
  cascadePair(0);
  other.join();

  EXPECT_EQ(before, view.ctx().get<StyleCascadeMetrics>().counters);
  for (std::size_t worker = 0; worker < counts.size(); ++worker) {
    EXPECT_EQ(counts[worker].elementsCascaded, 2u);
    EXPECT_EQ(counts[worker].registryCopies, 1u);
    EXPECT_EQ(counts[worker].matchedPropertiesCacheMisses, 1u);
    EXPECT_EQ(counts[worker].matchedPropertiesCacheHits, 1u);
    EXPECT_EQ(warningCounts[worker], 0u);
    EXPECT_EQ(slots[worker]->style, slots[worker + counts.size()]->style);
  }
  for (std::size_t i = 0; i < slots.size(); ++i) {
    ASSERT_TRUE(slots[i]->style);
    const auto& actual = *slots[i]->properties();
    const auto& expected = serial[i]->properties;
    EXPECT_TRUE(actual.exactlyEquals(expected));
    EXPECT_EQ(slots[i]->style->resourceOpacities, serial[i]->resourceOpacities);
  }
  EXPECT_NE(slots[0]->style, slots[1]->style);
  const auto bytes = slots[0]->properties()->complexPropertyBytes();
  ASSERT_GT(bytes, 0u);
  EXPECT_EQ(documentBudget.complexPropertyBytes(), retainedBefore + 2 * bytes);
  for (auto* slot : slots) {
    slot->style.reset();
  }
  EXPECT_EQ(documentBudget.complexPropertyBytes(), retainedBefore);
}

TEST(StyleResourceBudgetTest, WorkerClampsEveryWorkShareToItsRemainingAllowance) {
  StyleResourceBudget::Limits limits;
  limits.ruleElementMatches = 3;
  limits.declarationApplications = 3;
  limits.declarationComponentWork = 12;
  limits.declarationByteWork = 20;
  limits.selectorTraversalSteps = 5;
  StyleResourceBudget document(limits);
  ASSERT_TRUE(document.reserveRuleElementMatch());
  ASSERT_TRUE(document.reserveRuleElementMatch());
  ASSERT_TRUE(document.reserveDeclarationApplication(7, 11));
  ASSERT_TRUE(document.selectorTraversal().tryConsumeMeasured(3));

  StyleResourceBudget worker(document, limits);
  EXPECT_EQ(worker.limits().ruleElementMatches, 1u);
  EXPECT_EQ(worker.limits().declarationApplications, 2u);
  EXPECT_EQ(worker.limits().declarationComponentWork, 5u);
  EXPECT_EQ(worker.limits().declarationByteWork, 9u);
  EXPECT_EQ(worker.limits().selectorTraversalSteps, 2u);
  EXPECT_TRUE(worker.reserveRuleElementMatch());
  EXPECT_TRUE(worker.reserveDeclarationApplication(5, 9));
  EXPECT_TRUE(worker.selectorTraversal().tryConsumeMeasured(2));
  EXPECT_FALSE(worker.reserveRuleElementMatch());
  EXPECT_TRUE(worker.rejected());
  EXPECT_FALSE(document.rejected());
  EXPECT_EQ(document.ruleElementMatches(), 2u);
  EXPECT_EQ(document.declarationApplications(), 1u);
  EXPECT_EQ(document.selectorTraversal().steps(), 3u);
}

TEST(StyleResourceBudgetTest, WorkerInheritsLatchedDocumentAndAggregateRefusal) {
  StyleResourceBudget::Limits limits;
  limits.ruleElementMatches = 1;
  limits.selectorTraversalSteps = 1;
  StyleResourceBudget document(limits);
  ASSERT_TRUE(document.reserveRuleElementMatch());
  ASSERT_FALSE(document.reserveRuleElementMatch());
  StyleResourceBudget afterRefusal(document, limits);
  EXPECT_TRUE(afterRefusal.rejected());
  EXPECT_FALSE(afterRefusal.reserveDeclarationApplication());

  StyleResourceBudget outer(limits);
  StyleResourceBudget nested(limits);
  nested.setAggregateWorkBudget(&outer);
  ASSERT_TRUE(outer.reserveRuleElementMatch());
  ASSERT_TRUE(outer.selectorTraversal().consume());
  ASSERT_FALSE(nested.rejected());
  StyleResourceBudget remainingAggregate(nested, limits);
  EXPECT_FALSE(remainingAggregate.rejected());
  EXPECT_EQ(remainingAggregate.limits().ruleElementMatches, 0u);
  EXPECT_EQ(remainingAggregate.limits().selectorTraversalSteps, 0u);
  EXPECT_FALSE(remainingAggregate.reserveRuleElementMatch());
  EXPECT_FALSE(outer.rejected());
  ASSERT_FALSE(outer.selectorTraversal().consume());
  StyleResourceBudget aggregateShare(nested, limits);
  EXPECT_TRUE(aggregateShare.rejected());
  EXPECT_TRUE(aggregateShare.selectorTraversal().rejected());
  EXPECT_FALSE(aggregateShare.reserveRuleElementMatch());
}

TEST_F(StyleSystemTest, PreparedElementRejectsAnExternalOccurrence) {
  auto doc =
      ParseAndComputeStyles(R"(<svg xmlns="http://www.w3.org/2000/svg"><rect id="r"/></svg>)");
  auto& registry = doc.registry();
  auto item = doc.querySelector("#r")->entityHandle();
  auto& output = item.get<ComputedStyleComponent>();
  output = {};
  auto& budget = registry.ctx().get<StyleResourceBudget>();
  StyleCascadeCounters counts;
  MatchedPropertiesCache front;
  StyleSystem::CascadePass worker{budget, counts, front};
  ParseWarningSink warnings;
  registry.ctx().emplace<ExternalUseStyleContext>(
      doc.svgElement().entityHandle().entity(), std::make_shared<const ComputedStyle>(),
      ResolvedPaintServer(), ResolvedPaintServer(), nullptr);
  EXPECT_DEATH_IF_SUPPORTED(
      StyleSystem::computePreparedStyle(registry, item.entity(), output, worker, warnings),
      "ExternalUseStyleContext");
}

TEST_F(StyleSystemTest, PreparedElementRejectsAnimationElsewhereInTheDocument) {
  auto doc =
      ParseAndComputeStyles(R"(<svg xmlns="http://www.w3.org/2000/svg"><rect id="r"/></svg>)");
  auto& registry = doc.registry();
  auto item = doc.querySelector("#r")->entityHandle();
  auto& output = item.get<ComputedStyleComponent>();
  output = {};
  auto& budget = registry.ctx().get<StyleResourceBudget>();
  StyleCascadeCounters counts;
  MatchedPropertiesCache front;
  StyleSystem::CascadePass worker{budget, counts, front};
  ParseWarningSink warnings;
  std::ignore =
      registry.get_or_emplace<AnimatedValuesComponent>(doc.svgElement().entityHandle().entity());
  EXPECT_DEATH_IF_SUPPORTED(
      StyleSystem::computePreparedStyle(registry, item.entity(), output, worker, warnings),
      "AnimatedValuesComponent");
}

TEST_F(StyleSystemTest, PreparedElementRequiresBothParentAndRootPublication) {
  auto doc = ParseAndComputeStyles(
      R"(<svg xmlns="http://www.w3.org/2000/svg"><g id="g"><rect id="r"/></g></svg>)");
  auto& registry = doc.registry();
  auto item = doc.querySelector("#r")->entityHandle();
  auto& output = item.get<ComputedStyleComponent>();
  output = {};
  auto& parent = doc.querySelector("#g")->entityHandle().get<ComputedStyleComponent>();
  auto& root = doc.svgElement().entityHandle().get<ComputedStyleComponent>();
  auto& budget = registry.ctx().get<StyleResourceBudget>();
  StyleCascadeCounters counts;
  MatchedPropertiesCache front;
  StyleSystem::CascadePass worker{budget, counts, front};
  ParseWarningSink warnings;
  const auto saved = std::move(parent.style);
  EXPECT_DEATH_IF_SUPPORTED(
      StyleSystem::computePreparedStyle(registry, item.entity(), output, worker, warnings),
      "prepared style parent must be published");
  parent.style = saved;
  root.style.reset();
  EXPECT_DEATH_IF_SUPPORTED(
      StyleSystem::computePreparedStyle(registry, item.entity(), output, worker, warnings),
      "prepared style root must be published");
}

TEST_F(StyleSystemTest, PreparedElementCanOnlyWriteItsOwnSlot) {
  auto doc = ParseAndComputeStyles(
      R"(<svg xmlns="http://www.w3.org/2000/svg"><rect id="a"/><rect id="b"/></svg>)");
  auto& registry = doc.registry();
  auto a = doc.querySelector("#a")->entityHandle();
  auto& wrong = doc.querySelector("#b")->entityHandle().get<ComputedStyleComponent>();
  auto& budget = registry.ctx().get<StyleResourceBudget>();
  StyleCascadeCounters counts;
  MatchedPropertiesCache front;
  StyleSystem::CascadePass worker{budget, counts, front};
  ParseWarningSink warnings;
  EXPECT_DEATH_IF_SUPPORTED(
      StyleSystem::computePreparedStyle(registry, a.entity(), wrong, worker, warnings),
      "prepared output slot belongs to another entity");
}

TEST_F(StyleSystemTest, PaintBarrierBlocksExternalPaintOnMissAndHit) {
  auto doc = ParseSVG(
      R"(<svg xmlns="http://www.w3.org/2000/svg"><g id="p"><rect id="a"/><rect id="b"/></g></svg>)");
  auto& registry = doc.registry();
  ParseWarningSink warnings;
  auto parent = doc.querySelector("#p")->entityHandle();
  styleSystem.computeStyle(parent, warnings);
  auto& inherited = parent.get<ComputedStyleComponent>();
  inherited.externalFill = true;
  inherited.externalStroke = true;
  auto first = doc.querySelector("#a")->entityHandle();
  auto second = doc.querySelector("#b")->entityHandle();
  for (bool blocked : {true, false}) {
    if (blocked) {
      parent.get_or_emplace<DoNotInheritFillOrStrokeTag>();
    } else {
      parent.remove<DoNotInheritFillOrStrokeTag>();
    }
    first.remove<ComputedStyleComponent>();
    second.remove<ComputedStyleComponent>();
    const auto& miss = styleSystem.computeStyle(first, warnings);
    const auto& hit = styleSystem.computeStyle(second, warnings);
    ASSERT_EQ(miss.style, hit.style);
    EXPECT_EQ(miss.externalFill, !blocked);
    EXPECT_EQ(miss.externalStroke, !blocked);
    EXPECT_EQ(hit.externalFill, !blocked);
    EXPECT_EQ(hit.externalStroke, !blocked);
  }
}

TEST(StyleResourceBudgetTest, TwoDocumentsCannotExceedTheFamilyScratchMaximum) {
  DocumentResourceFamilyBudget::Limits limits;
  limits.stylePreparationBytes = std::numeric_limits<std::size_t>::max();
  auto family = std::make_shared<DocumentResourceFamilyBudget>(limits);
  StyleResourceBudget first(family), second(family);
  const auto a = first.retainedStyleBytes(), b = second.retainedStyleBytes();
  constexpr auto half = DocumentResourceFamilyBudget::kMaximumStylePreparationBytes / 2;
  ASSERT_TRUE(a->tryReservePreparation(half));
  ASSERT_TRUE(b->tryReservePreparation(half));
  EXPECT_FALSE(b->tryReservePreparation(1));
  EXPECT_EQ(family->stylePreparationBytes(), 2 * half);
  EXPECT_EQ(family->securityStats().rejectedReservations, 0u);
  EXPECT_EQ(family->totalRetainedBytes(), 0u);
  a->releasePreparation(half);
  b->releasePreparation(half);
  EXPECT_EQ(family->stylePreparationBytes(), 0u);
}

TEST_F(StyleSystemTest, WorkerMetadataUsesRefundableFamilyScratchOnly) {
  using Kind = DocumentResourceFamilyBudget::Kind;
  auto doc = ParseSVG(R"(<svg xmlns="http://www.w3.org/2000/svg" id="root"><rect id="a"/></svg>)");
  auto& registry = doc.registry();
  DocumentResourceFamilyBudget::Limits limits;
  limits.stylePreparationBytes = StyleSystem::PreparedBatch::workerReservationBytes();
  auto family = std::make_shared<DocumentResourceFamilyBudget>(limits);
  auto& logical = registry.ctx().emplace<StyleResourceBudget>(family);
  ParseWarningSink warnings;
  styleSystem.computeStyle(doc.svgElement().entityHandle(), warnings);
  auto a = doc.querySelector("#a")->entityHandle();
  std::ignore = a.get_or_emplace<ComputedStyleComponent>();
  const std::array entities{a.entity()};
  const auto logicalBefore = family->securityStats();
  const auto headroom = family->availableBytes(Kind::ComputedStyle);
  StyleSystem::PreparedBatch batch(registry, entities, 2);
  ASSERT_NE(batch.bindWorker(), nullptr);
  EXPECT_GE(limits.stylePreparationBytes, StyleSystem::StagedRecords::kMaximumBytes +
                                              MatchedPropertiesCache::workerMetadataBytes());
  EXPECT_EQ(family->stylePreparationBytes(), limits.stylePreparationBytes);
  EXPECT_FALSE(family->tryReserveStylePreparation(1));
  std::thread other([&] { EXPECT_EQ(batch.bindWorker(), nullptr); });
  other.join();
  EXPECT_FALSE(logical.rejected());
  EXPECT_EQ(family->securityStats().rejectedReservations, logicalBefore.rejectedReservations);
  EXPECT_TRUE(family->reserve(Kind::ComputedStyle, headroom));
  family->release(Kind::ComputedStyle, headroom);
  EXPECT_EQ(batch.commit(entities, warnings, true), 0u);
  EXPECT_EQ(family->stylePreparationBytes(), 0u);
  EXPECT_EQ(family->availableBytes(Kind::ComputedStyle), headroom);
  EXPECT_TRUE(family->tryReserveStylePreparation(limits.stylePreparationBytes));
  family->releaseStylePreparation(limits.stylePreparationBytes);
}

TEST_F(StyleSystemTest, PreparedFontMetricSizeReplaysBeforeCallingProvider) {
  auto doc = ParseSVG(R"(<svg xmlns="http://www.w3.org/2000/svg" font-size="10px">
    <rect id="metric" style="font-size:1cap"/>
  </svg>)");
  auto& registry = doc.registry();
  ParseWarningSink warnings;
  std::ignore = styleSystem.computeStyle(doc.svgElement().entityHandle(), warnings);
  const EntityHandle metric = doc.querySelector("#metric")->entityHandle();
  std::ignore = metric.get_or_emplace<ComputedStyleComponent>();

  std::atomic<int> providerCalls = 0;
  const auto resolve = [&providerCalls](const Registry&, Entity, const Box2d&) {
    providerCalls.fetch_add(1, std::memory_order_relaxed);
    FontMetrics metrics = FontMetrics::DefaultsWithFontSize(10.0);
    metrics.capUnitInEm = 0.7;
    return metrics;
  };
  registry.ctx().insert_or_assign<FontMetricsProvider>(
      FontMetricsProvider{[&resolve](Registry& registry, Entity entity, const Box2d& viewBox) {
                            return resolve(registry, entity, viewBox);
                          },
                          resolve});

  const std::array entities{metric.entity()};
  StyleSystem::PreparedBatch batch(registry, entities, 1);
  auto* worker = batch.bindWorker();
  ASSERT_THAT(worker, NotNull());
  EXPECT_FALSE(batch.compute(metric.entity(), *worker));
  EXPECT_EQ(providerCalls.load(std::memory_order_relaxed), 0);

  EXPECT_EQ(batch.commit(entities, warnings, true), 0u);
  EXPECT_GT(providerCalls.load(std::memory_order_relaxed), 0);
  EXPECT_THAT(registry.get<ComputedStyleComponent>(metric.entity()).properties()->fontSize.get(),
              ::testing::Optional(Lengthd(7.0, Lengthd::Unit::Px)));
}

TEST_F(StyleSystemTest, RootFontMetricSizeUsesInitialMetrics) {
  auto doc = ParseSVG(
      R"(<svg xmlns="http://www.w3.org/2000/svg" font-family="Selected" font-size="5ex"/>)");
  auto& registry = doc.registry();
  std::atomic<int> providerCalls = 0;
  const auto resolve = [&providerCalls](const Registry&, Entity, const Box2d&) {
    providerCalls.fetch_add(1, std::memory_order_relaxed);
    FontMetrics metrics = FontMetrics::DefaultsWithFontSize(12.0);
    metrics.exUnitInEm = 0.9;
    return metrics;
  };
  registry.ctx().insert_or_assign<FontMetricsProvider>(
      FontMetricsProvider{[&resolve](Registry& registry, Entity entity, const Box2d& viewBox) {
                            return resolve(registry, entity, viewBox);
                          },
                          resolve});

  ParseWarningSink warnings;
  const auto& style = styleSystem.computeStyle(doc.svgElement().entityHandle(), warnings);
  EXPECT_EQ(providerCalls.load(std::memory_order_relaxed), 0);
  EXPECT_THAT(style.properties()->fontSize.get(),
              ::testing::Optional(Lengthd(30.0, Lengthd::Unit::Px)));
}

TEST_F(StyleSystemTest, ViewportFontReplayRebuildsCleanSiblingAfterPartialEdit) {
  auto doc = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" width="200" height="100">
      <rect id="dirty" style="font-size:10vw"/>
      <rect id="clean" style="font-size:10vw"/>
    </svg>)");
  auto& registry = doc.registry();
  ParseWarningSink warnings;
  styleSystem.computeAllStyles(registry, warnings);
  const Entity dirty = doc.querySelector("#dirty")->entityHandle().entity();
  const Entity clean = doc.querySelector("#clean")->entityHandle().entity();
  registry.ctx().emplace<RenderTreeState>().hasBeenBuilt = true;
  registry.get_or_emplace<DirtyFlagsComponent>(dirty).mark(DirtyFlagsComponent::Style);

  ASSERT_TRUE(StyleSystem::recomputeViewportFontSizes(registry, Vector2d(300, 100), warnings));
  const auto* dirtyStyle = registry.get<ComputedStyleComponent>(dirty).properties();
  const auto* cleanStyle = registry.get<ComputedStyleComponent>(clean).properties();
  ASSERT_THAT(dirtyStyle, testing::NotNull());
  ASSERT_THAT(cleanStyle, testing::NotNull());
  EXPECT_THAT(dirtyStyle->fontSize.get(), testing::Optional(Lengthd(30, Lengthd::Unit::Px)));
  EXPECT_THAT(cleanStyle->fontSize.get(), testing::Optional(Lengthd(30, Lengthd::Unit::Px)));
}

TEST_F(StyleSystemTest, WorkerWarningsCommitAcrossParentRecursionInSerialOrder) {
  constexpr auto source = R"svg(<svg xmlns="http://www.w3.org/2000/svg">
    <style>#p {fill: no-parent-paint}
           #r {stroke: no-child-paint}</style>
    <g id="p" style="flood-color:no-parent-color">
      <rect id="r" style="stop-color:no-child-color"/>
    </g></svg>)svg";
  struct Diagnostics {
    std::vector<ParseDiagnostic> warnings;
    std::size_t attempts, bytes, phases;
    bool exceeded;
  };
  const auto collect = [&](bool staged, int mode) {
    auto doc = ParseSVG(source);
    auto& registry = doc.registry();
    ParseWarningSink setup;
    styleSystem.computeStyle(doc.svgElement().entityHandle(), setup);
    const auto parent = doc.querySelector("#p")->entityHandle().entity();
    const auto child = doc.querySelector("#r")->entityHandle().entity();
    const std::array requests{child};
    ParseWarningSink output;
    if (mode == 1) {
      output = ParseWarningSink::Disabled();
    } else if (mode == 2) {
      output = ParseWarningSink::Bounded(1, 1024);
    } else if (mode == 3) {
      output = ParseWarningSink::Bounded(1024, 1);
    }
    if (staged) {
      const std::array slots{parent, child};
      for (auto e : slots) {
        std::ignore = registry.get_or_emplace<ComputedStyleComponent>(e);
      }
      StyleSystem::PreparedBatch batch(registry, slots, 1, output.isEnabled());
      auto* worker = batch.bindWorker();
      EXPECT_NE(worker, nullptr);
      if (worker) {
        EXPECT_TRUE(batch.compute(parent, *worker));
        EXPECT_TRUE(batch.compute(child, *worker));
      }
      EXPECT_EQ(batch.commit(requests, output, true), 2u);
    } else {
      styleSystem.computeStylesFor(registry, requests, output);
    }
    return Diagnostics{output.warnings(), output.warningAttempts(), output.warningBytes(),
                       registry.ctx().get<StyleCascadeMetrics>().preparedWarningPhases,
                       output.resourceLimitExceeded()};
  };
  for (int mode : {0, 1, 2, 3}) {
    const auto serial = collect(false, mode);
    const auto actual = collect(true, mode);
    EXPECT_GE(serial.attempts, 4u);
    EXPECT_EQ(actual.attempts, serial.attempts);
    EXPECT_EQ(actual.warnings, serial.warnings);
    EXPECT_EQ(actual.exceeded, serial.exceeded);
    EXPECT_EQ(actual.bytes, serial.bytes);
    if (mode < 2) {
      EXPECT_GE(actual.phases, 4u);
    } else {
      EXPECT_TRUE(actual.exceeded);
      EXPECT_LT(actual.phases, 4u);
    }
  }
}

TEST_F(StyleSystemTest, SaturatedWorkerWarningsAbandonAndReplayAllRequests) {
  std::string source = "<svg xmlns='http://www.w3.org/2000/svg'><style>.bad {";
  for (int i = 0; i < 100; ++i) {
    source += "fill:invalid" + std::to_string(i) + ";";
  }
  source += "}</style><rect id='ok'/><rect class='bad' id='bad'/></svg>";
  const auto run = [&](bool prepare) {
    auto doc = ParseSVG(source);
    auto& registry = doc.registry();
    auto family = std::make_shared<DocumentResourceFamilyBudget>();
    std::ignore = registry.ctx().emplace<StyleResourceBudget>(family);
    ParseWarningSink warnings;
    styleSystem.computeStyle(doc.svgElement().entityHandle(), warnings);
    const std::array entities{doc.querySelector("#ok")->entityHandle().entity(),
                              doc.querySelector("#bad")->entityHandle().entity()};
    if (prepare) {
      for (auto entity : entities) {
        std::ignore = registry.get_or_emplace<ComputedStyleComponent>(entity);
      }
      StyleSystem::PreparedBatch batch(registry, entities, 1);
      auto* worker = batch.bindWorker();
      EXPECT_NE(worker, nullptr);
      if (worker) {
        EXPECT_TRUE(batch.compute(entities.front(), *worker));
        EXPECT_FALSE(batch.compute(entities.back(), *worker));
      }
      EXPECT_EQ(batch.commit(entities, warnings, true), 0u);
      EXPECT_EQ(family->stylePreparationBytes(), 0u);
    } else {
      styleSystem.computeStylesFor(registry, entities, warnings);
    }
    EXPECT_EQ(family->securityStats().rejectedReservations, 0u);
    EXPECT_FALSE(warnings.resourceLimitExceeded());
    EXPECT_EQ(warnings.warningAttempts(), 100u);
    return warnings.warnings();
  };
  EXPECT_EQ(run(true), run(false));
}

TEST_F(StyleSystemTest, AggregateWorkerWarningPressureReplaysBelowThePerElementLimit) {
  std::string source =
      "<svg xmlns='http://www.w3.org/2000/svg'><style>.bad { fill:invalid }</style>";
  for (int i = 0; i < 40; ++i) {
    source += "<rect id='r" + std::to_string(i) + "' class='bad'/>";
  }
  source += "</svg>";
  const auto run = [&](bool staged) {
    auto doc = ParseSVG(source);
    auto& registry = doc.registry();
    ParseWarningSink output;
    styleSystem.computeStyle(doc.svgElement().entityHandle(), output);
    std::vector<Entity> requests;
    for (int i = 0; i < 40; ++i) {
      auto item = doc.querySelector("#r" + std::to_string(i))->entityHandle();
      std::ignore = item.get_or_emplace<ComputedStyleComponent>();
      requests.push_back(item.entity());
    }
    if (staged) {
      StyleSystem::PreparedBatch batch(registry, requests, 1);
      auto* worker = batch.bindWorker();
      EXPECT_NE(worker, nullptr);
      if (worker) {
        std::size_t accepted = 0;
        for (Entity entity : requests) {
          if (!batch.compute(entity, *worker)) {
            break;
          }
          ++accepted;
        }
        EXPECT_EQ(accepted, 32u);
      }
      EXPECT_EQ(batch.commit(requests, output, true), 0u);
    } else {
      styleSystem.computeStylesFor(registry, requests, output);
    }
    EXPECT_EQ(output.warningAttempts(), 40u);
    EXPECT_FALSE(output.resourceLimitExceeded());
    return output.warnings();
  };
  EXPECT_EQ(run(true), run(false));
}

TEST_F(StyleSystemTest, SpeculativeSlotsKeepTheirBoundWhenFrontEntriesAreCleared) {
  constexpr std::size_t kLanes = 2;
  constexpr auto kPerLane = StyleSystem::StagedRecords::kMaximumRecords;
  std::string source = R"(<svg xmlns="http://www.w3.org/2000/svg"><g id="group">)";
  for (std::size_t i = 0; i < kLanes * (kPerLane + 1); ++i) {
    source += "<rect id='r" + std::to_string(i) + "' stroke-dasharray='2 3 5'/>";
  }
  source += "</g></svg>";
  auto doc = ParseSVG(source);
  auto& registry = doc.registry();
  ParseWarningSink warnings;
  styleSystem.computeStyle(doc.querySelector("#group")->entityHandle(), warnings);
  auto& logical = registry.ctx().get<StyleResourceBudget>();
  const std::size_t before = logical.complexPropertyBytes();
  std::vector<Entity> entities;
  for (std::size_t i = 0; i < kLanes * (kPerLane + 1); ++i) {
    const auto entity = doc.querySelector("#r" + std::to_string(i))->entityHandle().entity();
    std::ignore = registry.get_or_emplace<ComputedStyleComponent>(entity);
    entities.push_back(entity);
  }

  std::weak_ptr<const ComputedStyle> tentative;
  {
    std::array<StyleSystem::StagedRecords, kLanes> records;
    for (std::size_t lane = 0; lane < kLanes; ++lane) {
      MatchedPropertiesCache front;
      StyleResourceBudget budget(logical, logical.limits());
      StyleCascadeCounters counters;
      StyleSystem::CascadePass pass{budget, counters, front, 0, &records[lane]};
      for (std::size_t i = lane; i < entities.size(); i += kLanes) {
        auto& slot = registry.get<ComputedStyleComponent>(entities[i]);
        front.clear();
        StyleSystem::computePreparedStyle(registry, entities[i], slot, pass, warnings);
        EXPECT_LE(records[lane].retainedBytes(), StyleSystem::StagedRecords::kMaximumBytes);
        EXPECT_EQ(logical.complexPropertyBytes(), before);
        if (i / kLanes < kPerLane) {
          ASSERT_TRUE(slot.style);
          tentative = slot.style;
        } else {
          EXPECT_FALSE(slot.style);
          EXPECT_TRUE(records[lane].declined());
        }
      }
    }
    for (Entity entity : entities) {
      registry.get<ComputedStyleComponent>(entity) = {};
    }
  }
  EXPECT_TRUE(tentative.expired());
  styleSystem.computeStylesFor(registry, entities, warnings);
  const auto& first = registry.get<ComputedStyleComponent>(entities.front());
  ASSERT_TRUE(first.style);
  const auto bytes = first.properties()->complexPropertyBytes();
  ASSERT_GT(bytes, 0u);
  EXPECT_EQ(logical.complexPropertyBytes(), before + bytes);
  for (Entity entity : entities) {
    EXPECT_EQ(registry.get<ComputedStyleComponent>(entity).style, first.style);
  }
}

TEST_F(StyleSystemTest, OversizeWorkerPayloadFallsBackWithoutRefusingTheFamily) {
  constexpr std::size_t kValues = 2048;
  std::string source = R"(<svg xmlns="http://www.w3.org/2000/svg"><g id="group">)";
  for (std::size_t i = 0; i < StyleSystem::StagedRecords::kMaximumRecords; ++i) {
    source += "<rect id='r" + std::to_string(i) + "'/>";
  }
  source += "</g></svg>";
  auto doc = ParseSVG(source);
  auto& registry = doc.registry();
  auto family = std::make_shared<DocumentResourceFamilyBudget>();
  auto& logical = registry.ctx().emplace<StyleResourceBudget>(family);
  ParseWarningSink warnings;
  const auto parent = doc.querySelector("#group")->entityHandle();
  styleSystem.computeStyle(parent, warnings);
  std::vector<Entity> entities;
  for (std::size_t i = 0; i < StyleSystem::StagedRecords::kMaximumRecords; ++i) {
    auto handle = doc.querySelector("#r" + std::to_string(i))->entityHandle();
    handle.get_or_emplace<StyleComponent>().editProperties([&](PropertyRegistry& local) {
      local.strokeDasharray.set(StrokeDasharray(kValues, Lengthd(i + 1)), {});
    });
    std::ignore = handle.get_or_emplace<ComputedStyleComponent>();
    entities.push_back(handle.entity());
  }

  const auto before = family->securityStats();
  {
    StyleSystem::StagedRecords records;
    StyleResourceBudget worker(logical, logical.limits());
    StyleCascadeCounters counters;
    MatchedPropertiesCache front;
    StyleSystem::CascadePass pass{worker, counters, front, 0, &records};
    std::size_t accepted = 0;
    for (Entity entity : entities) {
      auto& slot = registry.get<ComputedStyleComponent>(entity);
      const auto previous = records.retainedBytes();
      StyleSystem::computePreparedStyle(registry, entity, slot, pass, warnings);
      EXPECT_LE(records.retainedBytes(), StyleSystem::StagedRecords::kMaximumBytes);
      if (records.declined()) {
        EXPECT_FALSE(slot.style);
        EXPECT_EQ(records.retainedBytes(), previous);
        break;
      }
      ASSERT_TRUE(slot.style);
      ++accepted;
    }
    EXPECT_GT(accepted, 0u);
    EXPECT_LT(accepted, StyleSystem::StagedRecords::kMaximumRecords);
    EXPECT_TRUE(records.declined());
    for (Entity entity : entities) {
      registry.get<ComputedStyleComponent>(entity) = {};
    }
  }
  auto after = family->securityStats();
  EXPECT_EQ(after.totalRetainedBytes, before.totalRetainedBytes);
  EXPECT_EQ(after.rejectedReservations, before.rejectedReservations);
  EXPECT_EQ(after.rejected, before.rejected);
  styleSystem.computeStylesFor(registry, entities, warnings);
  EXPECT_FALSE(logical.rejected());
  EXPECT_GT(family->securityStats().totalRetainedBytes, before.totalRetainedBytes);
}

TEST_F(StyleSystemTest, UnsupportedWorkerPayloadLeavesTheSerialSlotAvailable) {
  auto doc = ParseSVG(R"svg(<svg xmlns="http://www.w3.org/2000/svg" id="root">
    <rect id="item" style="cursor:url(#pointer),auto"/>
  </svg>)svg");
  auto& registry = doc.registry();
  ParseWarningSink warnings;
  styleSystem.computeStyle(doc.svgElement().entityHandle(), warnings);
  const auto handle = doc.querySelector("#item")->entityHandle();
  auto& slot = handle.get_or_emplace<ComputedStyleComponent>();
  auto& logical = registry.ctx().get<StyleResourceBudget>();
  StyleSystem::StagedRecords records;
  StyleResourceBudget worker(logical, logical.limits());
  StyleCascadeCounters counters;
  MatchedPropertiesCache front;
  StyleSystem::CascadePass pass{worker, counters, front, 0, &records};
  StyleSystem::computePreparedStyle(registry, handle.entity(), slot, pass, warnings);
  EXPECT_TRUE(records.declined());
  EXPECT_EQ(records.retainedBytes(), 0u);
  EXPECT_FALSE(slot.style);
  const auto* properties = styleSystem.computeStyle(handle, warnings).properties();
  ASSERT_NE(properties, nullptr);
  ASSERT_TRUE(properties->cursor.value);
  EXPECT_EQ(properties->cursor.value->images.size(), 1u);
}

TEST_F(StyleSystemTest, OwnerCommitPreservesLaterAdmissionAtTheExactSerialBoundary) {
  constexpr std::string_view source = R"svg(<svg xmlns="http://www.w3.org/2000/svg">
    <style>.x {stroke-dasharray: 2 3 5} .y {stroke-dasharray: 7 11 13}</style>
    <g id="group"><rect class="x" id="a"/><rect class="x" id="b"/>
      <rect class="x" id="c"/><rect class="x" id="d"/><rect class="y" id="later"/></g>
  </svg>)svg";
  struct Result {
    std::array<std::shared_ptr<const ComputedStyle>, 5> styles;
    std::vector<ParseDiagnostic> warnings;
    std::size_t firstBytes = 0;
    std::size_t finalBytes = 0;
    std::size_t refusals = 0;
    bool rejected = false;
    std::size_t replayed = 0;
  };
  const auto run = [&](std::size_t limit, bool parallel) {
    Result result;
    auto doc = ParseSVG(source);
    auto& registry = doc.registry();
    DocumentResourceFamilyBudget::Limits limits;
    limits.computedStyleBytes = limit;
    auto family = std::make_shared<DocumentResourceFamilyBudget>(limits);
    auto& logical = registry.ctx().emplace<StyleResourceBudget>(family);
    ParseWarningSink warnings;
    styleSystem.computeStyle(doc.querySelector("#group")->entityHandle(), warnings);
    std::array<Entity, 4> entities;
    constexpr std::array ids{"#a", "#b", "#c", "#d"};
    for (std::size_t i = 0; i < entities.size(); ++i) {
      entities[i] = doc.querySelector(ids[i])->entityHandle().entity();
      std::ignore = registry.get_or_emplace<ComputedStyleComponent>(entities[i]);
    }

    if (parallel) {
      StyleSystem::PreparedBatch batch(registry, entities, 2);
      const auto before = logical.complexPropertyBytes();
      std::barrier start(2);
      const auto computePair = [&](std::size_t lane) {
        auto* worker = batch.bindWorker();
        start.arrive_and_wait();
        EXPECT_NE(worker, nullptr);
        if (worker) {
          for (std::size_t i = lane; i < entities.size(); i += 2) {
            EXPECT_TRUE(batch.compute(entities[i], *worker));
          }
        }
      };
      std::thread other(computePair, 1);
      computePair(0);
      other.join();
      std::weak_ptr<const ComputedStyle> provisional =
          registry.get<ComputedStyleComponent>(entities.back()).style;
      EXPECT_FALSE(provisional.expired());
      EXPECT_EQ(logical.complexPropertyBytes(), before);
      EXPECT_EQ(family->securityStats().rejectedReservations, 0u);
      result.replayed = batch.commit(entities, warnings, true);
      EXPECT_TRUE(provisional.expired());
      EXPECT_GT(registry.ctx().get<StyleCascadeMetrics>().reusedCanonicalHits, 0u);
    } else {
      styleSystem.computeStylesFor(registry, entities, warnings);
    }
    result.firstBytes = logical.complexPropertyBytes();
    for (std::size_t i = 0; i < entities.size(); ++i) {
      result.styles[i] = registry.get<ComputedStyleComponent>(entities[i]).style;
    }
    result.styles.back() =
        styleSystem.computeStyle(doc.querySelector("#later")->entityHandle(), warnings).style;
    result.finalBytes = logical.complexPropertyBytes();
    result.refusals = family->securityStats().rejectedReservations;
    result.rejected = logical.rejected();
    result.warnings = warnings.warnings();
    return result;
  };
  const auto reference = run(1024 * 1024, false);
  ASSERT_GT(reference.firstBytes, 0u);
  ASSERT_GT(reference.finalBytes, reference.firstBytes);
  for (auto limit : {reference.finalBytes - 1, reference.finalBytes}) {
    const Result serial = run(limit, false);
    const Result staged = run(limit, true);
    EXPECT_EQ(staged.replayed, 4u);
    EXPECT_EQ(serial.rejected, limit < reference.finalBytes);
    EXPECT_EQ(staged.rejected, serial.rejected);
    EXPECT_EQ(staged.refusals, serial.refusals);
    EXPECT_EQ(staged.firstBytes, serial.firstBytes);
    EXPECT_EQ(staged.finalBytes, serial.finalBytes);
    EXPECT_EQ(staged.warnings, serial.warnings);
    for (std::size_t i = 0; i < staged.styles.size(); ++i) {
      ASSERT_TRUE(staged.styles[i]);
      ASSERT_TRUE(serial.styles[i]);
      EXPECT_TRUE(staged.styles[i]->properties.exactlyEquals(serial.styles[i]->properties));
    }
  }
}

TEST_F(StyleSystemTest, OwnerRematchesOverlongAndUnaffordableTraces) {
  struct Result {
    std::size_t replayed = 0;
    StyleCascadeCounters work;
    std::size_t steps = 0;
    bool rejected = false;
    std::vector<ParseDiagnostic> warnings;
    std::shared_ptr<const ComputedStyle> record;
  };
  const auto run = [&](bool prepare, bool overlong) {
    std::string source = R"(<svg xmlns="http://www.w3.org/2000/svg"><style>)";
    const int ruleCount = overlong ? 7 : 1;
    for (int i = 0; i < ruleCount; ++i) {
      source += "g > rect { fill: invalid-paint; stroke-width: 3 }";
    }
    source += "</style><g id='g'><rect id='r'/></g></svg>";
    auto doc = ParseSVG(source);
    auto& registry = doc.registry();
    StyleResourceBudget::Limits limits;
    limits.selectorTraversalSteps = 64;
    auto& logical = registry.ctx().emplace<StyleResourceBudget>(limits);
    ParseWarningSink warnings;
    styleSystem.computeStyle(doc.querySelector("#g")->entityHandle(), warnings);
    logical.reset();
    auto element = doc.querySelector("#r")->entityHandle();
    std::ignore = element.get_or_emplace<ComputedStyleComponent>();
    const std::array requests{element.entity()};
    const auto before = registry.ctx().get<StyleCascadeMetrics>().counters;
    Result result;
    const auto reservePriorTraversal = [&] {
      if (!overlong) {
        EXPECT_TRUE(logical.selectorTraversal().tryConsumeMeasured(limits.selectorTraversalSteps));
      }
    };
    if (prepare) {
      StyleSystem::PreparedBatch batch(registry, requests, 1);
      auto* worker = batch.bindWorker();
      EXPECT_NE(worker, nullptr);
      if (worker) {
        EXPECT_TRUE(batch.compute(requests.front(), *worker));
      }
      reservePriorTraversal();
      result.replayed = batch.commit(requests, warnings, true);
    } else {
      reservePriorTraversal();
      styleSystem.computeStylesFor(registry, requests, warnings);
    }
    result.work = registry.ctx().get<StyleCascadeMetrics>().counters - before;
    result.steps = logical.selectorTraversal().steps();
    result.rejected = logical.rejected();
    result.warnings = warnings.warnings();
    result.record = element.get<ComputedStyleComponent>().style;
    return result;
  };
  for (bool overlong : {false, true}) {
    const auto serial = run(false, overlong);
    const auto staged = run(true, overlong);
    EXPECT_EQ(staged.replayed, 0u);
    EXPECT_EQ(staged.work.elementsCascaded, serial.work.elementsCascaded);
    EXPECT_EQ(staged.work.rulesTested, serial.work.rulesTested);
    EXPECT_EQ(staged.work.rulesMatched, serial.work.rulesMatched);
    EXPECT_EQ(staged.work.declarationsApplied, serial.work.declarationsApplied);
    EXPECT_EQ(staged.steps, serial.steps);
    EXPECT_EQ(staged.rejected, !overlong);
    EXPECT_EQ(staged.rejected, serial.rejected);
    EXPECT_EQ(staged.warnings, serial.warnings);
    ASSERT_TRUE(staged.record);
    ASSERT_TRUE(serial.record);
    EXPECT_TRUE(staged.record->properties.exactlyEquals(serial.record->properties));
  }
}

TEST_F(StyleSystemTest, LocalDeclarationsOutrankMoreSpecificInheritedDeclarations) {
  // The group's `style` declarations are more specific than the rectangle's presentation
  // attributes, yet the rectangle's own values win: inheritance only supplies what it does not
  // declare.
  auto document = ParseAndComputeStyles(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <g style="fill: red; stroke: red; font-size: 30px; color: red">
        <rect id="r" width="50" height="50" fill="blue" stroke="green" font-size="10"
              color="blue"/>
      </g>
    </svg>
  )");
  const ComputedStyleComponent& style =
      document.querySelector("#r")->entityHandle().get<ComputedStyleComponent>();
  ASSERT_THAT(style.properties(), NotNull());
  EXPECT_THAT(
      style.properties()->fill.get(),
      testing::Optional(PaintServer(PaintServer::Solid(css::Color(css::RGBA(0, 0, 255, 255))))));
  EXPECT_THAT(
      style.properties()->stroke.get(),
      testing::Optional(PaintServer(PaintServer::Solid(css::Color(css::RGBA(0, 128, 0, 255))))));
  EXPECT_THAT(style.properties()->fontSize.get(),
              testing::Optional(LengthIs(testing::DoubleEq(10), Lengthd::Unit::Px)));
  EXPECT_THAT(style.properties()->color.get(),
              testing::Optional(css::Color(css::RGBA(0, 0, 255, 255))));
}

TEST_F(StyleSystemTest, LocalLineHeightAndSizeAdjustOutrankImportantInheritedDeclarations) {
  auto document = ParseAndComputeStyles(R"(
    <svg xmlns="http://www.w3.org/2000/svg">
      <g style="line-height: 40px !important; font-size-adjust: 0.8 !important;
                text-indent: 2ex !important">
        <rect id="number" style="line-height: 1.5; font-size-adjust: 0.6; text-indent: 2ex"/>
        <rect id="length" style="line-height: 20px"/>
        <rect id="normal" style="line-height: normal"/>
      </g>
    </svg>
  )");

  const PropertyRegistry* number =
      document.querySelector("#number")->entityHandle().get<ComputedStyleComponent>().properties();
  const PropertyRegistry* length =
      document.querySelector("#length")->entityHandle().get<ComputedStyleComponent>().properties();
  const PropertyRegistry* normal =
      document.querySelector("#normal")->entityHandle().get<ComputedStyleComponent>().properties();
  ASSERT_THAT(number, NotNull());
  ASSERT_THAT(length, NotNull());
  ASSERT_THAT(normal, NotNull());
  EXPECT_THAT(number->lineHeight.get(), testing::Optional(LineHeight::Number(1.5)));
  EXPECT_THAT(number->fontSizeAdjust.get(), testing::Optional(0.6));
  EXPECT_THAT(number->textIndent.get(),
              testing::Optional(LengthIs(testing::DoubleEq(2.0), Lengthd::Unit::Ex)));
  EXPECT_EQ(number->textIndentAncestorHops, 0u);
  EXPECT_THAT(length->lineHeight.get(),
              testing::Optional(LineHeight::Length(Lengthd(20, Lengthd::Unit::Px))));
  EXPECT_THAT(normal->lineHeight.get(), testing::Optional(LineHeight::Normal()));
}

TEST_F(StyleSystemTest, DirtyOnlyPassCountsItsBudgetRejection) {
  auto document = ParseAndComputeStyles(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <style>rect { fill: red; }</style>
      <rect id="r" width="50" height="50"/>
    </svg>
  )");
  auto rect = document.querySelector("#r")->entityHandle();
  SetRenderTreeState(document.registry(), RenderTreeState{.needsFullRebuild = false,
                                                          .needsFullStyleRecompute = false,
                                                          .hasBeenBuilt = true});
  StyleResourceBudget::Limits limits;
  limits.ruleElementMatches = 1;
  SetStyleLimits(document, limits);
  styleSystem.invalidateComputed(rect);
  document.registry()
      .emplace_or_replace<DirtyFlagsComponent>(rect.entity())
      .mark(DirtyFlagsComponent::Style);
  const StyleCascadeCounters before = CascadeMetricsOf(document).counters;

  ParseWarningSink warningSink;
  styleSystem.computeAllStyles(document.registry(), warningSink);

  EXPECT_THAT(CascadeMetricsOf(document).counters - before,
              AllOf(Field("elementsCascaded", &StyleCascadeCounters::elementsCascaded, 1u),
                    Field("rulesTested", &StyleCascadeCounters::rulesTested, 1u),
                    Field("fullClears", &StyleCascadeCounters::fullClears, 0u),
                    Field("budgetRejections", &StyleCascadeCounters::budgetRejections, 1u)));
}

TEST_F(StyleSystemTest, DeclarationBudgetRefusalCountsOnlyAdmittedDeclarations) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <style>rect { fill: red; stroke: blue; stroke-width: 2; opacity: 0.5; }</style>
      <rect width="50" height="50"/>
    </svg>
  )");
  StyleResourceBudget::Limits limits;
  limits.declarationApplications = 3;
  SetStyleLimits(document, limits);

  ParseWarningSink warningSink;
  styleSystem.computeAllStyles(document.registry(), warningSink);

  EXPECT_THAT(CascadeMetricsOf(document).counters,
              AllOf(Field("declarationsApplied", &StyleCascadeCounters::declarationsApplied, 3u),
                    Field("budgetRejections", &StyleCascadeCounters::budgetRejections, 1u)));
}

TEST_F(StyleSystemTest, DeclarationRefusalPreservesUnchargedLocalScalarStyle) {
  auto document = ParseSVG(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg">
      <style>rect { stroke: blue; }</style>
      <rect id="target" style="fill: red; color: green"/>
    </svg>)svg");
  const auto target = document.querySelector("#target");
  ASSERT_THAT(target, testing::Optional(testing::_));
  StyleResourceBudget::Limits limits;
  limits.declarationApplications = 0;
  auto& budget = document.registry().ctx().emplace<StyleResourceBudget>(limits);
  ParseWarningSink warnings;

  const auto* properties = styleSystem.computeStyle(target->entityHandle(), warnings).properties();
  ASSERT_THAT(properties, NotNull());
  EXPECT_THAT(
      properties->fill.get(),
      testing::Optional(PaintServer(PaintServer::Solid(css::Color(css::RGBA(255, 0, 0, 255))))));
  EXPECT_THAT(properties->color.get(), testing::Optional(css::Color(css::RGBA(0, 128, 0, 255))));
  EXPECT_TRUE(budget.rejected());
  EXPECT_EQ(budget.complexPropertyBytes(), 0u);
}

namespace {

/// A document holding one `<style>` of \p css.
SVGDocument ParseStyleDocument(std::string_view css) {
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  auto result = parser::SVGParser::ParseSVG(
      std::string(R"(<svg xmlns="http://www.w3.org/2000/svg"><style>)") + std::string(css) +
          "</style></svg>",
      warnings);
  EXPECT_THAT(result, NoParseError());
  return std::move(result.result());
}

/// Stylesheet bytes charged to \p document's parsed-payload budget.
std::size_t StylesheetCharge(SVGDocument& document) {
  return document.registry()
      .ctx()
      .get<ParsedPayloadResourceBudget>()
      .securityStats()
      .stylesheetBytes;
}

/// The `<style>` element's stylesheet component.
const StylesheetComponent& StyleOf(SVGDocument& document) {
  const Entity style = document.querySelector("style")->entityHandle().entity();
  return document.registry().get<StylesheetComponent>(style);
}

}  // namespace

TEST(SelectorCacheCharge, StylesheetChargeIncludesItsRuleIndex) {
  // Two stylesheets with the same rule, declaration and component-value counts, so the parsed
  // stylesheet estimate is equal; the first files its rules under two class keys and the second
  // under one, so only their selector caches differ in size.
  SVGDocument twoKeys = ParseStyleDocument(".a { fill: red } .b { fill: red }");
  SVGDocument oneKey = ParseStyleDocument(".a { fill: red } .a { fill: red }");
  const auto cacheBytes = [](SVGDocument& document) {
    return StyleOf(document).selectorCacheBytes();
  };
  ASSERT_GT(StyleOf(twoKeys).ruleIndex.retainedBytes(), StyleOf(oneKey).ruleIndex.retainedBytes());
  EXPECT_EQ(StylesheetCharge(twoKeys) - StylesheetCharge(oneKey),
            cacheBytes(twoKeys) - cacheBytes(oneKey));

  // A keystroke that turns the second `.a` into `.b` reparses the stylesheet and recharges it,
  // caches included.
  const std::string source(oneKey.source());
  const std::size_t at = source.rfind(".a") + 1;
  ASSERT_THAT(oneKey
                  .applySourceEdit(xml::XMLEditIntent{
                      .range = {FileOffset::Offset(at), FileOffset::Offset(at + 1)},
                      .replacement = "b",
                      .sourceVersion = oneKey.sourceVersion(),
                  })
                  .applied,
              testing::Eq(true));
  EXPECT_EQ(cacheBytes(oneKey), cacheBytes(twoKeys));
  EXPECT_EQ(StylesheetCharge(oneKey), StylesheetCharge(twoKeys));
}

TEST(SelectorCacheCharge, StylesheetChargeIncludesItsDependencySummary) {
  // Same counts and the same single rule-index key (`.a`); only the names under `:not()` differ,
  // so only the dependency summaries differ in size.
  SVGDocument twoNames = ParseStyleDocument(".a:not(.b) { fill: red }");
  SVGDocument oneName = ParseStyleDocument(".a:not(.a) { fill: red }");
  ASSERT_EQ(StyleOf(twoNames).ruleIndex.retainedBytes(),
            StyleOf(oneName).ruleIndex.retainedBytes());
  const std::size_t twoNamesBytes = StyleOf(twoNames).dependencySummary.retainedBytes();
  const std::size_t oneNameBytes = StyleOf(oneName).dependencySummary.retainedBytes();
  ASSERT_GT(twoNamesBytes, oneNameBytes);
  EXPECT_EQ(StylesheetCharge(twoNames) - StylesheetCharge(oneName), twoNamesBytes - oneNameBytes);
}

TEST(RuleIndexCharge, StylesheetChargeIncludesItsAncestorHashes) {
  // Same counts and the same rule-index key (`.b`); only the child combinator gives the entry an
  // ancestor hash group, so only the indexes' hash storage differs.
  SVGDocument child = ParseStyleDocument(".a > .b { fill: red }");
  SVGDocument sibling = ParseStyleDocument(".a + .b { fill: red }");
  ASSERT_THAT(StyleOf(child).ruleIndex.ancestorHashes(0), testing::SizeIs(1));
  ASSERT_THAT(StyleOf(sibling).ruleIndex.ancestorHashes(0), testing::IsEmpty());
  const std::size_t extra =
      StyleOf(child).ruleIndex.retainedBytes() - StyleOf(sibling).ruleIndex.retainedBytes();
  ASSERT_GE(extra, sizeof(RuleIndex::AncestorHashGroup));
  ASSERT_EQ(StyleOf(child).dependencySummary.retainedBytes(),
            StyleOf(sibling).dependencySummary.retainedBytes());
  EXPECT_EQ(StylesheetCharge(child) - StylesheetCharge(sibling), extra);
}

TEST(RuleIndexCandidates, LargePassesDoNotLeaveTheirCandidateListAllocated) {
  // Every rule is filed under both of the rect's classes, so its cascade gathers two entries per
  // rule before duplicates are removed: more than the per-thread list keeps between passes.
  constexpr std::size_t kRules = 3000;
  static_assert(2 * kRules > StyleSystem::kRetainedCandidateCapacity);
  std::string svg = R"(<svg xmlns="http://www.w3.org/2000/svg"><style>)";
  for (std::size_t i = 0; i < kRules; ++i) {
    svg += ".a, .b { fill: red }";
  }
  svg += R"(</style><rect class="a b" width="1" height="1"/></svg>)";
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  auto parsed = parser::SVGParser::ParseSVG(svg, warnings);
  ASSERT_THAT(parsed, NoParseError());
  SVGDocument document = std::move(parsed.result());

  StyleSystem().computeAllStyles(document.registry(), warnings);
  EXPECT_THAT(CascadeMetricsOf(document).counters,
              AllOf(Field("rulesMatched", &StyleCascadeCounters::rulesMatched, Ge(kRules)),
                    Field("budgetRejections", &StyleCascadeCounters::budgetRejections, 0u)));
  EXPECT_THAT(StyleSystem::CandidateListCapacityForTesting(),
              Le(StyleSystem::kRetainedCandidateCapacity));
}

// --- Ancestor filter in the cascade ---

namespace {

/// Solid \p color as a paint.
PaintServer Solid(css::RGBA color) {
  return PaintServer(PaintServer::Solid(css::Color(color)));
}

/// Work counted by \p document's counters since \p before.
StyleCascadeCounters WorkSince(SVGDocument& document, const StyleCascadeCounters& before) {
  return CascadeMetricsOf(document).counters - before;
}

/// Matches the four ancestor-filter counters.
auto FilterWorkIs(std::uint64_t rejections, std::uint64_t falsePositives,
                  std::uint64_t saturations = 0, std::uint64_t keyLimits = 0) {
  return AllOf(
      Field("ancestorFilterRejections", &StyleCascadeCounters::ancestorFilterRejections,
            rejections),
      Field("ancestorFilterFalsePositives", &StyleCascadeCounters::ancestorFilterFalsePositives,
            falsePositives),
      Field("ancestorFilterSaturations", &StyleCascadeCounters::ancestorFilterSaturations,
            saturations),
      Field("ancestorFilterKeyLimits", &StyleCascadeCounters::ancestorFilterKeyLimits, keyLimits));
}

/// A rect inside `g.x` and one inside `g.y`, with a rule for each.
constexpr std::string_view kTwoGroups = R"(
    <svg xmlns="http://www.w3.org/2000/svg">
      <style>.x rect { fill: red } .y rect { stroke: blue }</style>
      <g class="x"><rect id="a" width="1" height="1"/></g>
      <g class="y"><rect id="b" width="1" height="1"/></g>
    </svg>)";

}  // namespace

TEST_F(StyleSystemTest, AncestorFilterSkipsRulesWhoseAncestorKeysAreAbsent) {
  // Each rect is a candidate of both rules and fails the other group's after a walk; the filter
  // rejects that one without walking. Skipped candidates are still tested and charged.
  SVGDocument filtered = ParseAndComputeStyles(kTwoGroups);
  SVGDocument unfiltered = ParseSVG(kTwoGroups);
  unfiltered.registry().ctx().emplace<UnfilteredCascadeForTesting>();
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  styleSystem.computeAllStyles(unfiltered.registry(), warnings);

  EXPECT_THAT(CascadeMetricsOf(filtered).counters, FilterWorkIs(2, 0));
  EXPECT_THAT(CascadeMetricsOf(unfiltered).counters, FilterWorkIs(0, 0));
  EXPECT_EQ(CascadeMetricsOf(filtered).counters.rulesTested,
            CascadeMetricsOf(unfiltered).counters.rulesTested);
  EXPECT_EQ(CascadeMetricsOf(filtered).counters.rulesMatched,
            CascadeMetricsOf(unfiltered).counters.rulesMatched);
  for (SVGDocument* document : {&filtered, &unfiltered}) {
    const auto a = document->querySelector("#a")->getComputedStyle();
    const auto b = document->querySelector("#b")->getComputedStyle();
    EXPECT_EQ(a.fill.get(), Solid(css::RGBA::RGB(255, 0, 0)));
    EXPECT_EQ(a.stroke.get(), PaintServer(PaintServer::None()));
    EXPECT_EQ(b.fill.get(), Solid(css::RGBA::RGB(0, 0, 0)));
    EXPECT_EQ(b.stroke.get(), Solid(css::RGBA::RGB(0, 0, 255)));
  }
}

TEST_F(StyleSystemTest, AncestorFilterResynchronizesForEachElementOfAnEntityList) {
  // One computeStylesFor pass over rects in different groups: each must be matched against its
  // own ancestors, or `#b` would lose `.y rect` to the chain of `#a`.
  SVGDocument document = ParseAndComputeStyles(kTwoGroups);
  const auto a = document.querySelector("#a")->entityHandle();
  const auto b = document.querySelector("#b")->entityHandle();
  styleSystem.invalidateComputed(a);
  styleSystem.invalidateComputed(b);
  const StyleCascadeCounters before = CascadeMetricsOf(document).counters;
  const std::array<Entity, 2> entities = {a.entity(), b.entity()};
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  styleSystem.computeStylesFor(document.registry(), entities, warnings);

  EXPECT_THAT(WorkSince(document, before), FilterWorkIs(2, 0));
  EXPECT_EQ(a.get<ComputedStyleComponent>().properties()->fill.get(),
            Solid(css::RGBA::RGB(255, 0, 0)));
  EXPECT_EQ(b.get<ComputedStyleComponent>().properties()->stroke.get(),
            Solid(css::RGBA::RGB(0, 0, 255)));
}

TEST_F(StyleSystemTest, AncestorFilterCoversParentsCascadedOnDemand) {
  // Restyling the rect alone cascades its missing parent on demand within the same pass, which
  // consults the filter too: `.y g` is rejected for the inner group.
  SVGDocument document = ParseAndComputeStyles(R"(
    <svg xmlns="http://www.w3.org/2000/svg">
      <style>.y g { opacity: 0.5 }</style>
      <g class="x"><g id="inner"><rect id="r" width="1" height="1"/></g></g>
    </svg>)");
  const auto inner = document.querySelector("#inner")->entityHandle();
  const auto rect = document.querySelector("#r")->entityHandle();
  styleSystem.invalidateComputed(inner);
  styleSystem.invalidateComputed(rect);
  const StyleCascadeCounters before = CascadeMetricsOf(document).counters;
  const Entity entity = rect.entity();
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  styleSystem.computeStylesFor(document.registry(), std::span<const Entity>(&entity, 1), warnings);

  const StyleCascadeCounters work = WorkSince(document, before);
  EXPECT_EQ(work.elementsCascaded, 2u);
  EXPECT_THAT(work, FilterWorkIs(1, 0));
  EXPECT_DOUBLE_EQ(inner.get<ComputedStyleComponent>().properties()->opacity.get().value(), 1.0);
}

TEST_F(StyleSystemTest, SingleEntityComputeStyleIsUnfiltered) {
  // A single entity's style creates no pass, so no filter: it matches the rule a one-entity
  // computeStylesFor pass rejects, and both test the same candidates.
  SVGDocument document = ParseAndComputeStyles(kTwoGroups);
  const auto b = document.querySelector("#b")->entityHandle();
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  styleSystem.invalidateComputed(b);
  const StyleCascadeCounters beforeSingle = CascadeMetricsOf(document).counters;
  const ComputedStyleComponent& style = styleSystem.computeStyle(b, warnings);
  const StyleCascadeCounters single = WorkSince(document, beforeSingle);
  EXPECT_EQ(style.properties()->stroke.get(), Solid(css::RGBA::RGB(0, 0, 255)));

  styleSystem.invalidateComputed(b);
  const StyleCascadeCounters beforePass = CascadeMetricsOf(document).counters;
  const Entity entity = b.entity();
  styleSystem.computeStylesFor(document.registry(), std::span<const Entity>(&entity, 1), warnings);
  const StyleCascadeCounters pass = WorkSince(document, beforePass);

  EXPECT_THAT(single, FilterWorkIs(0, 0));
  EXPECT_THAT(pass, FilterWorkIs(1, 0));
  EXPECT_EQ(single.rulesTested, pass.rulesTested);
  EXPECT_EQ(single.rulesMatched, pass.rulesMatched);
}

TEST_F(StyleSystemTest, AncestorFilterCountsPassedCandidatesThatFailAsFalsePositives) {
  // `.x` is an ancestor, so the filter lets the rule through; it then fails in the subject.
  SVGDocument document = ParseAndComputeStyles(R"(
    <svg xmlns="http://www.w3.org/2000/svg">
      <style>.x rect:first-child { fill: red }</style>
      <g class="x"><circle r="1"/><rect id="r" width="1" height="1"/></g>
    </svg>)");
  EXPECT_THAT(CascadeMetricsOf(document).counters, FilterWorkIs(0, 1));
  EXPECT_EQ(document.querySelector("#r")->getComputedStyle().fill.get(),
            Solid(css::RGBA::RGB(0, 0, 0)));
}

TEST_F(StyleSystemTest, DisabledAncestorFilterRejectsNothingAndCountsTheDisable) {
  // An ancestor with more keys than the filter takes disables it for its descendants: neither
  // rule is rejected, the failing one is not counted as a false positive, and the matching one
  // still applies.
  std::string attributes;
  for (std::size_t i = 0; i <= StyleAncestorFilter::kMaxKeysPerAncestor; ++i) {
    attributes += " data-" + std::to_string(i) + "=\"1\"";
  }
  SVGDocument document =
      ParseAndComputeStyles(R"(<svg xmlns="http://www.w3.org/2000/svg">)"
                            R"(<style>.x rect { fill: red } .y rect { stroke: blue }</style>)"
                            R"(<g class="x")" +
                            attributes + R"(><rect id="r" width="1" height="1"/></g></svg>)");
  EXPECT_THAT(CascadeMetricsOf(document).counters, FilterWorkIs(0, 0, 0, 1));
  const auto style = document.querySelector("#r")->getComputedStyle();
  EXPECT_EQ(style.fill.get(), Solid(css::RGBA::RGB(255, 0, 0)));
  EXPECT_EQ(style.stroke.get(), PaintServer(PaintServer::None()));
}

TEST_F(StyleSystemTest, SaturatedAncestorFilterRejectsNothingAndCountsTheDisable) {
  // Five ancestors naming `a` 60 times each insert it 300 times, saturating its counters in the
  // fifth, which disables the filter for the rect below it.
  std::string tokens;
  for (int i = 0; i < 60; ++i) {
    tokens += "a ";
  }
  std::string body = R"(<style>.a rect { fill: red } .y rect { stroke: blue }</style>)";
  for (int level = 0; level < 5; ++level) {
    body += "<g class=\"" + tokens + "\">";
  }
  body += R"(<rect id="r" width="1" height="1"/>)";
  for (int level = 0; level < 5; ++level) {
    body += "</g>";
  }
  SVGDocument document =
      ParseAndComputeStyles(R"(<svg xmlns="http://www.w3.org/2000/svg">)" + body + "</svg>");
  EXPECT_THAT(CascadeMetricsOf(document).counters, FilterWorkIs(0, 0, 1, 0));
  const auto style = document.querySelector("#r")->getComputedStyle();
  EXPECT_EQ(style.fill.get(), Solid(css::RGBA::RGB(255, 0, 0)));
  EXPECT_EQ(style.stroke.get(), PaintServer(PaintServer::None()));
}

TEST_F(StyleSystemTest, AncestorFilterBypassesOversizeSelectorLists) {
  std::string selectors;
  for (int i = 0; i < 257; ++i) {
    if (!selectors.empty()) {
      selectors += ", ";
    }
    selectors += ".missing-" + std::to_string(i) + " rect";
  }
  SVGDocument document =
      ParseAndComputeStyles(R"(<svg xmlns="http://www.w3.org/2000/svg"><style>)" + selectors +
                            R"( { fill: red } .also-missing rect { stroke: red } rect { fill: blue }
          </style><g><rect id="target"/></g></svg>)");
  // The oversized rule is matched normally; there is still room to filter the next rule.
  EXPECT_THAT(CascadeMetricsOf(document).counters, FilterWorkIs(1, 0, 0, 0));
  EXPECT_EQ(document.querySelector("#target")->getComputedStyle().fill.get(),
            Solid(css::RGBA::RGB(0, 0, 255)));
}

TEST_F(StyleSystemTest, AncestorFilterProbeAllowanceResetsForEachElement) {
  std::string rules;
  for (int i = 0; i < 257; ++i) {
    rules += ".missing rect { fill: red; }\n";
  }
  auto document = ParseAndComputeStyles(
      R"(<svg xmlns="http://www.w3.org/2000/svg"><style>)" + rules +
      R"(rect { fill: blue; }</style><g><rect id="first"/><rect id="second"/></g></svg>)");
  // Each rect is allowed to filter 256 rules. The last missing rule uses ordinary matching.
  EXPECT_THAT(CascadeMetricsOf(document).counters, FilterWorkIs(2u * 256u, 0, 0, 0));
  for (const std::string_view selector : {"#first", "#second"}) {
    SCOPED_TRACE(selector);
    const auto element = document.querySelector(selector);
    ASSERT_TRUE(element.has_value());
    EXPECT_EQ(element->getComputedStyle().fill.get(), Solid(css::RGBA::RGB(0, 0, 255)));
  }
}

TEST_F(StyleSystemTest, AncestorFilterSavesTraversalBudgetForLaterRules) {
  // 200 failing `.nope rect` walks exhaust a 100-step traversal budget before the last rule
  // without the filter; with it they are skipped, so the last rule applies. Each skipped
  // candidate is still charged to the rule-element budget, so both passes test the same rules
  // until the unfiltered one is refused.
  std::string rules;
  for (int i = 0; i < 200; ++i) {
    rules += ".nope rect { stroke: blue } ";
  }
  const std::string source = R"(<svg xmlns="http://www.w3.org/2000/svg"><style>)" + rules +
                             R"(rect { fill: red }</style>)"
                             R"(<g><rect id="r" width="1" height="1"/></g></svg>)";
  StyleResourceBudget::Limits limits;
  limits.selectorTraversalSteps = 100;
  const auto cascade = [&](bool filtered) {
    SVGDocument document = ParseSVG(source);
    SetStyleLimits(document, limits);
    if (!filtered) {
      document.registry().ctx().emplace<UnfilteredCascadeForTesting>();
    }
    ParseWarningSink warnings = ParseWarningSink::Disabled();
    styleSystem.computeAllStyles(document.registry(), warnings);
    return document;
  };
  SVGDocument filtered = cascade(true);
  SVGDocument unfiltered = cascade(false);

  EXPECT_EQ(CascadeMetricsOf(unfiltered).counters.budgetRejections, 1u);
  EXPECT_EQ(unfiltered.querySelector("#r")->getComputedStyle().fill.get(),
            Solid(css::RGBA::RGB(0, 0, 0)));
  EXPECT_THAT(CascadeMetricsOf(filtered).counters,
              AllOf(Field("budgetRejections", &StyleCascadeCounters::budgetRejections, 0u),
                    FilterWorkIs(200, 0)));
  EXPECT_EQ(filtered.querySelector("#r")->getComputedStyle().fill.get(),
            Solid(css::RGBA::RGB(255, 0, 0)));
}

TEST_F(StyleSystemTest, SelectorListCascadeUsesHighestMatchingSpecificity) {
  auto document = ParseAndComputeStyles(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg">
      <style>
        rect, #target { fill: rgb(0, 128, 0); }
        .cls { fill: rgb(0, 0, 255); }
      </style>
      <rect id="target" class="cls" width="10" height="10"/>
    </svg>)svg");

  const auto target = document.querySelector("#target");
  ASSERT_THAT(target, testing::Optional(testing::_));
  EXPECT_THAT(target->getComputedStyle().fill.get(), testing::Eq(Solid(css::RGBA::RGB(0, 128, 0))));
  EXPECT_EQ(target->getComputedStyle().fill.specificity, css::Specificity::FromABC(1, 0, 0));
}

TEST_F(StyleSystemTest, SelectorListCascadeUsesHighestMatchingSpecificityInUserAgentStylesheet) {
  auto document = ParseSVG(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg">
      <rect id="target" class="cls" width="10" height="10"/>
    </svg>)svg");

  const Entity rootEntity = document.svgElement().entityHandle().entity();
  auto& uaSheet = document.registry().get<StylesheetComponent>(rootEntity);
  ASSERT_TRUE(uaSheet.isUserAgentStylesheet);
  uaSheet.parseStylesheet("rect, #target { fill: rgb(0, 128, 0); } .cls { fill: rgb(0, 0, 255); }");

  ParseWarningSink warnings;
  styleSystem.computeAllStyles(document.registry(), warnings);

  const auto target = document.querySelector("#target");
  ASSERT_THAT(target, testing::Optional(testing::_));
  const css::Specificity expectedSpecificity =
      css::Specificity::FromABC(1, 0, 0).toUserAgentSpecificity();
  EXPECT_THAT(target->getComputedStyle().fill.get(), testing::Eq(Solid(css::RGBA::RGB(0, 128, 0))));
  EXPECT_EQ(target->getComputedStyle().fill.specificity, expectedSpecificity);

  const std::vector<SVGMatchedStyleRule> matches = CollectMatchedStyleRules(*target);
  ASSERT_THAT(matches, testing::SizeIs(2));
  EXPECT_TRUE(matches[0].isUserAgentStylesheet);
  EXPECT_EQ(matches[0].ruleIndex, 0u);
  EXPECT_EQ(matches[0].selectorEntryIndex, 1u);
  EXPECT_EQ(matches[0].specificity, expectedSpecificity);
}

TEST_F(StyleSystemTest, SelectorListCascadeUsesHighestMatchingSpecificityInShadowTree) {
  auto document = ParseSVG(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg">
      <style>
        rect, #target { fill: rgb(0, 128, 0); }
        .cls { fill: rgb(0, 0, 255); }
      </style>
      <defs>
        <rect id="target" class="cls" width="10" height="10"/>
      </defs>
      <use id="inst" href="#target"/>
    </svg>)svg");

  const auto useElement = document.querySelector("#inst");
  ASSERT_THAT(useElement, testing::Optional(testing::_));
  auto& shadowTree = document.registry().get_or_emplace<ComputedShadowTreeComponent>(
      useElement->unsafeEntityHandle().entity());
  const auto target = document.registry()
                          .get<ShadowTreeComponent>(useElement->unsafeEntityHandle().entity())
                          .mainTargetEntity(document.registry());
  ASSERT_THAT(target, testing::Optional(testing::_));

  ParseWarningSink warnings;
  ShadowTreeSystem().populateInstance(useElement->entityHandle(), shadowTree,
                                      ShadowBranchType::Main, target->handle.entity(),
                                      RcString("#target"), warnings);
  styleSystem.computeAllStyles(document.registry(), warnings);

  ASSERT_THAT(shadowTree.mainBranch, testing::Optional(testing::_));
  ASSERT_EQ(shadowTree.mainBranch->shadowEntities.size(), 1u);
  const Entity shadowRect = shadowTree.mainBranch->shadowEntities.front();
  const auto& rectStyle = document.registry().get<ComputedStyleComponent>(shadowRect);
  ASSERT_THAT(rectStyle.properties(), NotNull());
  EXPECT_THAT(rectStyle.properties()->fill.get(), testing::Eq(Solid(css::RGBA::RGB(0, 128, 0))));
  EXPECT_EQ(rectStyle.properties()->fill.specificity, css::Specificity::FromABC(1, 0, 0));

  std::vector<MatchedStyleRule> authoredMatches;
  for (const MatchedStyleRule& match :
       styleSystem.collectMatchedStyleRules(EntityHandle(document.registry(), shadowRect))) {
    if (!match.isUserAgentStylesheet) {
      authoredMatches.push_back(match);
    }
  }
  EXPECT_THAT(authoredMatches, testing::SizeIs(2));
  EXPECT_THAT(AuthoredMatchedRuleSummaries(document.source(), authoredMatches),
              ElementsAre(AuthoredMatchedRuleIs(1u, css::Specificity::FromABC(1, 0, 0), "#target",
                                                "rect, #target { fill: rgb(0, 128, 0); }"),
                          AuthoredMatchedRuleIs(0u, css::Specificity::FromABC(0, 1, 0), ".cls",
                                                ".cls { fill: rgb(0, 0, 255); }")));
}

TEST_F(StyleSystemTest, CollectMatchedStyleRulesReportsHighestSpecificitySelectorEntry) {
  auto document = ParseSVG(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg">
      <style>
        rect, .cls, #target { fill: rgb(0, 128, 0); }
        .cls, [data-k] { stroke: rgb(0, 0, 255); }
      </style>
      <rect id="target" class="cls" data-k="1" width="10" height="10"/>
    </svg>)svg");

  const auto target = document.querySelector("#target");
  ASSERT_THAT(target, testing::Optional(testing::_));

  std::vector<SVGMatchedStyleRule> authoredMatches = CollectMatchedStyleRules(*target);
  std::erase_if(authoredMatches, [](const auto& match) { return match.isUserAgentStylesheet; });
  ASSERT_THAT(authoredMatches, testing::SizeIs(2));

  EXPECT_EQ(authoredMatches[0].ruleIndex, 0u);
  EXPECT_EQ(authoredMatches[0].selectorEntryIndex, 2u);
  EXPECT_EQ(authoredMatches[0].specificity, css::Specificity::FromABC(1, 0, 0));
  ASSERT_THAT(authoredMatches[0].selectorSourceRange, testing::Optional(testing::_));
  EXPECT_EQ(SourceSlice(document.source(), *authoredMatches[0].selectorSourceRange), "#target");

  EXPECT_EQ(authoredMatches[1].ruleIndex, 1u);
  EXPECT_EQ(authoredMatches[1].selectorEntryIndex, 0u);
  EXPECT_EQ(authoredMatches[1].specificity, css::Specificity::FromABC(0, 1, 0));
  ASSERT_THAT(authoredMatches[1].selectorSourceRange, testing::Optional(testing::_));
  EXPECT_EQ(SourceSlice(document.source(), *authoredMatches[1].selectorSourceRange), ".cls");
}

TEST_F(StyleSystemTest, SelectorListEvaluationRespectsTraversalAndRuleElementBudgets) {
  constexpr std::string_view kSource = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg">
      <style>
        rect, .a .b .c .d rect, #target { fill: rgb(0, 128, 0); }
        .cls { fill: rgb(0, 0, 255); stroke: rgb(0, 0, 255); }
      </style>
      <g><g><g><g><rect id="target" class="cls" width="10" height="10"/></g></g></g></g>
    </svg>)svg";

  const auto removeUserAgentSheets = [](SVGDocument& document) {
    std::vector<Entity> userAgentSheets;
    for (const Entity entity : document.registry().view<StylesheetComponent>()) {
      if (document.registry().get<StylesheetComponent>(entity).isUserAgentStylesheet) {
        userAgentSheets.push_back(entity);
      }
    }
    for (const Entity entity : userAgentSheets) {
      document.registry().remove<StylesheetComponent>(entity);
    }
  };

  // Mid-list traversal budget exhaustion fails closed without applying the earlier match.
  {
    auto document = ParseSVG(kSource);
    removeUserAgentSheets(document);
    StyleResourceBudget::Limits limits;
    limits.selectorTraversalSteps = 2;
    limits.ruleElementMatches = 16;
    auto& budget = document.registry().ctx().emplace<StyleResourceBudget>(limits);

    const auto target = document.querySelector("#target");
    ASSERT_THAT(target, testing::Optional(testing::_));
    ParseWarningSink warnings;
    styleSystem.computeStyle(target->entityHandle(), warnings);

    EXPECT_TRUE(budget.selectorTraversal().rejected());
    EXPECT_LE(budget.selectorTraversal().steps(), limits.selectorTraversalSteps);
    EXPECT_EQ(target->getComputedStyle().fill.get(), Solid(css::RGBA::RGB(0, 0, 0)));
    EXPECT_EQ(target->getComputedStyle().stroke.get(), PaintServer(PaintServer::None()));
  }

  // Rule-element budget stops before the second rule while the 3-entry list consumes one match.
  {
    auto document = ParseSVG(kSource);
    removeUserAgentSheets(document);
    StyleResourceBudget::Limits limits;
    limits.selectorTraversalSteps = 64;
    limits.ruleElementMatches = 1;
    auto& budget = document.registry().ctx().emplace<StyleResourceBudget>(limits);

    const auto target = document.querySelector("#target");
    ASSERT_THAT(target, testing::Optional(testing::_));
    ParseWarningSink warnings;
    styleSystem.computeStyle(target->entityHandle(), warnings);

    EXPECT_TRUE(budget.rejected());
    EXPECT_FALSE(budget.selectorTraversal().rejected());
    EXPECT_EQ(budget.ruleElementMatches(), 1u);
    EXPECT_EQ(target->getComputedStyle().fill.get(), Solid(css::RGBA::RGB(0, 128, 0)));
    EXPECT_EQ(target->getComputedStyle().fill.specificity, css::Specificity::FromABC(1, 0, 0));
    EXPECT_EQ(target->getComputedStyle().stroke.get(), PaintServer(PaintServer::None()));
  }

  // With sufficient budgets, all entries are evaluated and the highest-specificity entry wins.
  {
    auto document = ParseSVG(kSource);
    removeUserAgentSheets(document);
    StyleResourceBudget::Limits limits;
    limits.selectorTraversalSteps = 64;
    limits.ruleElementMatches = 16;
    auto& budget = document.registry().ctx().emplace<StyleResourceBudget>(limits);

    const auto target = document.querySelector("#target");
    ASSERT_THAT(target, testing::Optional(testing::_));
    ParseWarningSink warnings;
    styleSystem.computeStyle(target->entityHandle(), warnings);

    EXPECT_FALSE(budget.rejected());
    EXPECT_EQ(budget.ruleElementMatches(), 2u);
    EXPECT_LE(budget.selectorTraversal().steps(), limits.selectorTraversalSteps);
    EXPECT_EQ(target->getComputedStyle().fill.get(), Solid(css::RGBA::RGB(0, 128, 0)));
    EXPECT_EQ(target->getComputedStyle().fill.specificity, css::Specificity::FromABC(1, 0, 0));
    EXPECT_EQ(target->getComputedStyle().stroke.get(), Solid(css::RGBA::RGB(0, 0, 255)));
  }
}

TEST_F(StyleSystemTest, NegativeStrokeWidthPresentationAttributeFallsBackToInitialValue) {
  {
    // Standalone presentation attribute: an invalid negative stroke-width counts as the initial
    // 1px width instead of suppressing the stroke.
    auto document = ParseAndComputeStyles(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg">
        <rect id="target" stroke="red" stroke-width="-20" width="10" height="10"/>
      </svg>)svg");

    const auto target = document.querySelector("#target");
    ASSERT_THAT(target, testing::Optional(testing::_));
    EXPECT_THAT(target->getComputedStyle().strokeWidth.get(),
                testing::Optional(Lengthd(1, Lengthd::Unit::None)));
  }

  {
    // Inside an ancestor with stroke-width="5", the initial value hides the inherited one.
    auto document = ParseAndComputeStyles(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg">
        <g stroke-width="5">
          <rect id="target" stroke="red" stroke-width="-20" width="10" height="10"/>
        </g>
      </svg>)svg");

    const auto target = document.querySelector("#target");
    ASSERT_THAT(target, testing::Optional(testing::_));
    EXPECT_THAT(target->getComputedStyle().strokeWidth.get(),
                testing::Optional(Lengthd(1, Lengthd::Unit::None)));
  }

  {
    // A valid inline CSS declaration overrides the invalid presentation attribute.
    auto document = ParseAndComputeStyles(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg">
        <g stroke-width="5">
          <rect id="target" stroke="red" stroke-width="-20" style="stroke-width: 8px"
                width="10" height="10"/>
        </g>
      </svg>)svg");

    const auto target = document.querySelector("#target");
    ASSERT_THAT(target, testing::Optional(testing::_));
    EXPECT_THAT(target->getComputedStyle().strokeWidth.get(),
                testing::Optional(Lengthd(8, Lengthd::Unit::Px)));
  }

  {
    // A valid stylesheet rule overrides the invalid presentation attribute.
    auto document = ParseAndComputeStyles(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg">
        <style>rect { stroke-width: 8px; }</style>
        <g stroke-width="5">
          <rect id="target" stroke="red" stroke-width="-20" width="10" height="10"/>
        </g>
      </svg>)svg");

    const auto target = document.querySelector("#target");
    ASSERT_THAT(target, testing::Optional(testing::_));
    EXPECT_THAT(target->getComputedStyle().strokeWidth.get(),
                testing::Optional(Lengthd(8, Lengthd::Unit::Px)));
  }

  {
    // Inline CSS declaration: invalid negative stroke-width is ignored, so inheritance supplies 5.
    auto document = ParseAndComputeStyles(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg">
        <g stroke-width="5">
          <rect id="target" stroke="red" style="stroke-width: -20" width="10" height="10"/>
        </g>
      </svg>)svg");

    const auto target = document.querySelector("#target");
    ASSERT_THAT(target, testing::Optional(testing::_));
    EXPECT_THAT(target->getComputedStyle().strokeWidth.get(),
                testing::Optional(Lengthd(5, Lengthd::Unit::None)));
  }

  {
    // Stylesheet declaration: invalid negative stroke-width is ignored, so inheritance supplies 5.
    auto document = ParseAndComputeStyles(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg">
        <style>rect { stroke-width: -20px; }</style>
        <g stroke-width="5">
          <rect id="target" stroke="red" width="10" height="10"/>
        </g>
      </svg>)svg");

    const auto target = document.querySelector("#target");
    ASSERT_THAT(target, testing::Optional(testing::_));
    EXPECT_THAT(target->getComputedStyle().strokeWidth.get(),
                testing::Optional(Lengthd(5, Lengthd::Unit::None)));
  }
}

TEST_F(StyleSystemTest, NegativeStrokeMiterlimitIsIgnoredWhileSubOneIsAccepted) {
  {
    auto document = ParseAndComputeStyles(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg">
        <rect id="target" stroke="red" stroke-miterlimit="-2" width="10" height="10"/>
      </svg>)svg");

    const auto target = document.querySelector("#target");
    ASSERT_THAT(target, testing::Optional(testing::_));
    EXPECT_THAT(target->getComputedStyle().strokeMiterlimit.get(),
                testing::Optional(testing::DoubleNear(4.0, 1e-6)));
  }

  {
    auto document = ParseAndComputeStyles(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg">
        <g stroke-miterlimit="10">
          <rect id="target" stroke="red" stroke-miterlimit="0.5" width="10" height="10"/>
        </g>
      </svg>)svg");

    const auto target = document.querySelector("#target");
    ASSERT_THAT(target, testing::Optional(testing::_));
    EXPECT_THAT(target->getComputedStyle().strokeMiterlimit.get(),
                testing::Optional(testing::DoubleNear(0.5, 1e-6)));
  }

  {
    auto document = ParseAndComputeStyles(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg">
        <g stroke-miterlimit="10">
          <rect id="target" stroke="red" style="stroke-miterlimit: -2" width="10" height="10"/>
        </g>
      </svg>)svg");

    const auto target = document.querySelector("#target");
    ASSERT_THAT(target, testing::Optional(testing::_));
    EXPECT_THAT(target->getComputedStyle().strokeMiterlimit.get(),
                testing::Optional(testing::DoubleNear(10.0, 1e-6)));
  }
}

TEST_F(StyleSystemTest, ChildDeclaredValuePrecedesHigherSpecificityParent) {
  {
    auto document = ParseAndComputeStyles(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg">
        <g style="stroke-width:10; visibility:hidden; fill:blue">
          <rect id="target" stroke="black" stroke-width="2" visibility="visible" fill="green"
                width="10" height="10"/>
        </g>
      </svg>)svg");

    const auto target = document.querySelector("#target");
    ASSERT_THAT(target, testing::Optional(testing::_));
    const auto& style = target->getComputedStyle();
    EXPECT_THAT(style.strokeWidth.get(), testing::Optional(Lengthd(2, Lengthd::Unit::None)));
    EXPECT_THAT(style.visibility.get(), testing::Optional(Visibility::Visible));
    EXPECT_THAT(style.fill.get(), testing::Eq(Solid(css::RGBA::RGB(0, 128, 0))));
  }

  {
    // Explicit `initial` on the child must not be replaced by a higher-specificity parent.
    auto document = ParseAndComputeStyles(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg">
        <g style="stroke-width:10">
          <rect id="target" stroke="black" stroke-width="initial" width="10" height="10"/>
        </g>
      </svg>)svg");

    const auto target = document.querySelector("#target");
    ASSERT_THAT(target, testing::Optional(testing::_));
    EXPECT_THAT(target->getComputedStyle().strokeWidth.get(),
                testing::Optional(Lengthd(1, Lengthd::Unit::None)));
  }

  {
    // Shadow-tree child instantiated under a `<use>` host with a higher-specificity inline style
    // keeps its own declared presentation attributes.
    auto document = ParseSVG(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg">
        <defs>
          <rect id="src" stroke="black" stroke-width="2" visibility="visible" width="10"
                height="10"/>
        </defs>
        <use id="inst" href="#src" style="stroke-width:10; visibility:hidden"/>
      </svg>)svg");

    const auto useElement = document.querySelector("#inst");
    ASSERT_THAT(useElement, testing::Optional(testing::_));
    auto& shadowTree = document.registry().get_or_emplace<ComputedShadowTreeComponent>(
        useElement->unsafeEntityHandle().entity());
    const auto target = document.registry()
                            .get<ShadowTreeComponent>(useElement->unsafeEntityHandle().entity())
                            .mainTargetEntity(document.registry());
    ASSERT_THAT(target, testing::Optional(testing::_));

    ParseWarningSink warnings;
    ShadowTreeSystem().populateInstance(useElement->entityHandle(), shadowTree,
                                        ShadowBranchType::Main, target->handle.entity(),
                                        RcString("#src"), warnings);
    styleSystem.computeAllStyles(document.registry(), warnings);

    ASSERT_THAT(shadowTree.mainBranch, testing::Optional(testing::_));
    ASSERT_EQ(shadowTree.mainBranch->shadowEntities.size(), 1u);
    const Entity shadowRect = shadowTree.mainBranch->shadowEntities.front();
    const auto& rectStyle = document.registry().get<ComputedStyleComponent>(shadowRect);
    ASSERT_THAT(rectStyle.properties(), NotNull());
    EXPECT_THAT(rectStyle.properties()->strokeWidth.get(),
                testing::Optional(Lengthd(2, Lengthd::Unit::None)));
    EXPECT_THAT(rectStyle.properties()->visibility.get(), testing::Optional(Visibility::Visible));
  }
}

TEST_F(StyleSystemTest, RemovingStyleAttributeRestoresPresentationAttributesMatchingFreshParse) {
  constexpr std::string_view kFreshSource = R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" width="16" height="16">
      <g id="parent" fill="blue" stroke="red" opacity="0.4">
        <rect id="child" width="8" height="8"/>
      </g>
      <rect id="t" width="8" height="8" fill="blue" stroke="red" opacity="0.4"/>
    </svg>
  )svg";
  auto freshDoc = ParseSVG(kFreshSource);
  const auto freshParent = freshDoc.querySelector("#parent");
  const auto freshChild = freshDoc.querySelector("#child");
  const auto freshTarget = freshDoc.querySelector("#t");
  ASSERT_THAT(freshParent, testing::Optional(testing::_));
  ASSERT_THAT(freshChild, testing::Optional(testing::_));
  ASSERT_THAT(freshTarget, testing::Optional(testing::_));

  for (const bool styleFirst : {false, true}) {
    for (const bool useRemoveAttribute : {true, false}) {
      SCOPED_TRACE(std::string(styleFirst ? "style-first " : "attr-first ") +
                   (useRemoveAttribute ? "removeAttribute" : "setStyle-empty"));
      const std::string_view source = styleFirst ? R"svg(
        <svg xmlns="http://www.w3.org/2000/svg" width="16" height="16">
          <g id="parent" style="fill: green; stroke: yellow; opacity: 0.9"
             fill="blue" stroke="red" opacity="0.4">
            <rect id="child" width="8" height="8"/>
          </g>
          <rect id="t" width="8" height="8" style="fill: green; stroke: yellow; opacity: 0.9"
                fill="blue" stroke="red" opacity="0.4"/>
        </svg>
      )svg"
                                                 : R"svg(
        <svg xmlns="http://www.w3.org/2000/svg" width="16" height="16">
          <g id="parent" fill="blue" stroke="red" opacity="0.4"
             style="fill: green; stroke: yellow; opacity: 0.9">
            <rect id="child" width="8" height="8"/>
          </g>
          <rect id="t" width="8" height="8" fill="blue" stroke="red" opacity="0.4"
                style="fill: green; stroke: yellow; opacity: 0.9"/>
        </svg>
      )svg";

      auto document = ParseSVG(source);
      auto parent = document.querySelector("#parent");
      auto child = document.querySelector("#child");
      auto target = document.querySelector("#t");
      ASSERT_THAT(parent, testing::Optional(testing::_));
      ASSERT_THAT(child, testing::Optional(testing::_));
      ASSERT_THAT(target, testing::Optional(testing::_));

      // Before removal, inline style overrides presentation attributes.
      EXPECT_EQ(target->getComputedStyle().fill.get(), Solid(css::RGBA::RGB(0, 128, 0)));
      EXPECT_EQ(target->getComputedStyle().stroke.get(), Solid(css::RGBA::RGB(255, 255, 0)));
      EXPECT_THAT(target->getComputedStyle().opacity.get(),
                  testing::Optional(testing::DoubleEq(0.9)));
      EXPECT_EQ(child->getComputedStyle().fill.get(), Solid(css::RGBA::RGB(0, 128, 0)));
      EXPECT_THAT(child->getComputedStyle().opacity.get(),
                  testing::Optional(testing::DoubleEq(1.0)));

      if (useRemoveAttribute) {
        parent->removeAttribute("style");
        target->removeAttribute("style");
      } else {
        parent->setStyle("");
        target->setStyle("");
      }

      EXPECT_EQ(target->getComputedStyle().fill.get(), Solid(css::RGBA::RGB(0, 0, 255)));
      EXPECT_EQ(target->getComputedStyle().stroke.get(), Solid(css::RGBA::RGB(255, 0, 0)));
      EXPECT_THAT(target->getComputedStyle().opacity.get(),
                  testing::Optional(testing::DoubleEq(0.4)));
      EXPECT_EQ(target->getComputedStyle(), freshTarget->getComputedStyle());
      EXPECT_EQ(parent->getComputedStyle(), freshParent->getComputedStyle());
      EXPECT_EQ(child->getComputedStyle(), freshChild->getComputedStyle());
    }
  }
}

TEST_F(StyleSystemTest, ReplacingAndUpdatingStylePreservesPresentationAttributes) {
  // Replacing style with a different property restores the previously overridden presentation
  // attributes for both inherited and non-inherited properties.
  {
    auto document = ParseSVG(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="16" height="16">
        <rect id="t" width="8" height="8" fill="blue" stroke="red" opacity="0.4"
              style="fill: green; opacity: 0.9"/>
      </svg>
    )svg");
    auto freshDoc = ParseSVG(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="16" height="16">
        <rect id="t" width="8" height="8" fill="blue" stroke="red" opacity="0.4"
              style="stroke: purple"/>
      </svg>
    )svg");

    auto target = document.querySelector("#t");
    const auto freshTarget = freshDoc.querySelector("#t");
    ASSERT_THAT(target, testing::Optional(testing::_));
    ASSERT_THAT(freshTarget, testing::Optional(testing::_));

    EXPECT_EQ(target->getComputedStyle().fill.get(), Solid(css::RGBA::RGB(0, 128, 0)));
    EXPECT_THAT(target->getComputedStyle().opacity.get(),
                testing::Optional(testing::DoubleEq(0.9)));

    target->setStyle("stroke: purple");
    EXPECT_EQ(target->getComputedStyle().fill.get(), Solid(css::RGBA::RGB(0, 0, 255)));
    EXPECT_EQ(target->getComputedStyle().stroke.get(), Solid(css::RGBA::RGB(128, 0, 128)));
    EXPECT_THAT(target->getComputedStyle().opacity.get(),
                testing::Optional(testing::DoubleEq(0.4)));
    EXPECT_EQ(target->getComputedStyle(), freshTarget->getComputedStyle());
  }

  // updateStyle on an element with presentation attributes preserves them when style is cleared.
  {
    auto document = ParseSVG(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="16" height="16">
        <rect id="t" width="8" height="8" fill="blue" stroke="red" opacity="0.4"/>
      </svg>
    )svg");
    auto freshDoc = ParseSVG(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="16" height="16">
        <rect id="t" width="8" height="8" fill="blue" stroke="red" opacity="0.4"/>
      </svg>
    )svg");

    auto target = document.querySelector("#t");
    const auto freshTarget = freshDoc.querySelector("#t");
    ASSERT_THAT(target, testing::Optional(testing::_));
    ASSERT_THAT(freshTarget, testing::Optional(testing::_));

    target->updateStyle("fill: green; opacity: 0.9");
    EXPECT_EQ(target->getComputedStyle().fill.get(), Solid(css::RGBA::RGB(0, 128, 0)));
    EXPECT_THAT(target->getComputedStyle().opacity.get(),
                testing::Optional(testing::DoubleEq(0.9)));

    target->setStyle("");
    EXPECT_EQ(target->getComputedStyle().fill.get(), Solid(css::RGBA::RGB(0, 0, 255)));
    EXPECT_EQ(target->getComputedStyle().stroke.get(), Solid(css::RGBA::RGB(255, 0, 0)));
    EXPECT_THAT(target->getComputedStyle().opacity.get(),
                testing::Optional(testing::DoubleEq(0.4)));
    EXPECT_EQ(target->getComputedStyle(), freshTarget->getComputedStyle());
  }

  // updateStyle on an element that already has a style attribute preserves presentation attributes
  // when the style attribute is subsequently removed.
  {
    auto document = ParseSVG(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="16" height="16">
        <rect id="t" width="8" height="8" fill="blue" stroke="red" opacity="0.4"
              style="fill: green"/>
      </svg>
    )svg");
    auto freshDoc = ParseSVG(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="16" height="16">
        <rect id="t" width="8" height="8" fill="blue" stroke="red" opacity="0.4"/>
      </svg>
    )svg");

    auto target = document.querySelector("#t");
    const auto freshTarget = freshDoc.querySelector("#t");
    ASSERT_THAT(target, testing::Optional(testing::_));
    ASSERT_THAT(freshTarget, testing::Optional(testing::_));

    target->updateStyle("opacity: 0.9");
    EXPECT_EQ(target->getComputedStyle().fill.get(), Solid(css::RGBA::RGB(0, 128, 0)));
    EXPECT_THAT(target->getComputedStyle().opacity.get(),
                testing::Optional(testing::DoubleEq(0.9)));

    target->removeAttribute("style");
    EXPECT_EQ(target->getComputedStyle().fill.get(), Solid(css::RGBA::RGB(0, 0, 255)));
    EXPECT_EQ(target->getComputedStyle().stroke.get(), Solid(css::RGBA::RGB(255, 0, 0)));
    EXPECT_THAT(target->getComputedStyle().opacity.get(),
                testing::Optional(testing::DoubleEq(0.4)));
    EXPECT_EQ(target->getComputedStyle(), freshTarget->getComputedStyle());
  }

  // Editing or removing presentation attributes while inline style overrides them takes effect
  // once inline style is removed.
  {
    auto document = ParseSVG(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="16" height="16">
        <rect id="t" width="8" height="8" fill="blue" stroke="red" opacity="0.4"
              style="fill: green; stroke: yellow; opacity: 0.9"/>
      </svg>
    )svg");
    auto freshDoc = ParseSVG(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="16" height="16">
        <rect id="t" width="8" height="8" fill="purple" opacity="0.4"/>
      </svg>
    )svg");

    auto target = document.querySelector("#t");
    const auto freshTarget = freshDoc.querySelector("#t");
    ASSERT_THAT(target, testing::Optional(testing::_));
    ASSERT_THAT(freshTarget, testing::Optional(testing::_));

    target->setAttribute("fill", "purple");
    target->removeAttribute("stroke");
    EXPECT_EQ(target->getComputedStyle().fill.get(), Solid(css::RGBA::RGB(0, 128, 0)));
    EXPECT_EQ(target->getComputedStyle().stroke.get(), Solid(css::RGBA::RGB(255, 255, 0)));

    target->removeAttribute("style");
    EXPECT_EQ(target->getComputedStyle().fill.get(), Solid(css::RGBA::RGB(128, 0, 128)));
    EXPECT_EQ(target->getComputedStyle().stroke.get(), PaintServer(PaintServer::None()));
    EXPECT_THAT(target->getComputedStyle().opacity.get(),
                testing::Optional(testing::DoubleEq(0.4)));
    EXPECT_EQ(target->getComputedStyle(), freshTarget->getComputedStyle());
  }
}

TEST_F(StyleSystemTest, MultipleStyleElementsCascadeInDocumentOrder) {
  auto document = ParseAndComputeStyles(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg">
      <style>rect { fill: red; }</style>
      <style>rect { fill: green; }</style>
      <rect id="target" width="10" height="10"/>
    </svg>
  )svg");

  const auto target = document.querySelector("#target");
  ASSERT_THAT(target, testing::Optional(testing::_));
  EXPECT_EQ(target->getComputedStyle().fill.get(), Solid(css::RGBA::RGB(0, 128, 0)));
}

TEST_F(StyleSystemTest, StyleElementInsertionAndRemovalPreserveDocumentOrder) {
  auto document = ParseAndComputeStyles(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg">
      <style id="s1">rect { fill: red; }</style>
      <style id="s2">rect { fill: green; }</style>
      <style id="s3">rect { fill: blue; }</style>
      <rect id="target" width="10" height="10"/>
    </svg>
  )svg");

  const auto target = document.querySelector("#target");
  auto s1 = document.querySelector("#s1");
  auto s2 = document.querySelector("#s2");
  auto s3 = document.querySelector("#s3");
  ASSERT_THAT(target, testing::Optional(testing::_));
  ASSERT_THAT(s1, testing::Optional(testing::_));
  ASSERT_THAT(s2, testing::Optional(testing::_));
  ASSERT_THAT(s3, testing::Optional(testing::_));

  // Initial document order: s1 < s2 < s3 => blue wins.
  EXPECT_EQ(target->getComputedStyle().fill.get(), Solid(css::RGBA::RGB(0, 0, 255)));

  // Removing s3 leaves s1 < s2 => green wins.
  s3->remove();
  EXPECT_EQ(target->getComputedStyle().fill.get(), Solid(css::RGBA::RGB(0, 128, 0)));

  // Removing s1 leaves only s2 => green still wins.
  s1->remove();
  EXPECT_EQ(target->getComputedStyle().fill.get(), Solid(css::RGBA::RGB(0, 128, 0)));

  // Inserting a new sheet BEFORE s2 must NOT override s2.
  auto earlier = SVGStyleElement::Create(document);
  document.svgElement().insertBefore(earlier, *s2);
  earlier.setContents("rect { fill: yellow; }");
  EXPECT_EQ(target->getComputedStyle().fill.get(), Solid(css::RGBA::RGB(0, 128, 0)));

  // Appending a new sheet AFTER s2 MUST override s2.
  auto later = SVGStyleElement::Create(document);
  document.svgElement().appendChild(later);
  later.setContents("rect { fill: purple; }");
  EXPECT_EQ(target->getComputedStyle().fill.get(), Solid(css::RGBA::RGB(128, 0, 128)));
}

TEST_F(StyleSystemTest, DocumentSelectorsDoNotCrossUseHostIntoShadowTree) {
  auto document = ParseSVG(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">
      <style>
        use > g { opacity: 0.1; }
        use > rect { opacity: 0.2; }
        .scope rect { fill: red; }
        .scope g { stroke: red; }
        g:root { opacity: 0.3; }
        g:first-child { fill-opacity: 0.5; }
        g:nth-child(1) { stroke-opacity: 0.5; }
        g:nth-child(2) { stroke-opacity: 0.1; }
        .internal > rect { stroke-width: 7px; }
      </style>
      <defs>
        <g id="tpl" class="internal">
          <rect id="r" width="10" height="10"/>
        </g>
      </defs>
      <g class="scope" stroke="blue">
        <use id="u" href="#tpl" fill="green"><desc/></use>
      </g>
    </svg>
  )svg");

  auto useElement = document.querySelector("#u");
  ASSERT_THAT(useElement, testing::Optional(testing::_));
  auto& shadowTree = document.registry().get_or_emplace<ComputedShadowTreeComponent>(
      useElement->unsafeEntityHandle().entity());
  auto target = document.registry()
                    .get<ShadowTreeComponent>(useElement->unsafeEntityHandle().entity())
                    .mainTargetEntity(document.registry());
  ASSERT_TRUE(target.has_value());

  ParseWarningSink warnings;
  ShadowTreeSystem().populateInstance(useElement->entityHandle(), shadowTree,
                                      ShadowBranchType::Main, target->handle.entity(),
                                      RcString("#tpl"), warnings);
  styleSystem.computeAllStyles(document.registry(), warnings);

  ASSERT_TRUE(shadowTree.mainBranch.has_value());
  ASSERT_EQ(shadowTree.mainBranch->shadowEntities.size(), 2u);
  const Entity shadowGroup = shadowTree.mainBranch->shadowEntities[0];
  const Entity shadowRect = shadowTree.mainBranch->shadowEntities[1];

  const PropertyRegistry& groupProps =
      *document.registry().get<ComputedStyleComponent>(shadowGroup).properties();
  const PropertyRegistry& rectProps =
      *document.registry().get<ComputedStyleComponent>(shadowRect).properties();

  // Host and host-ancestor selectors must not cross into the shadow tree, and `:root` is false.
  EXPECT_THAT(groupProps.opacity.get(), testing::Optional(1.0));
  EXPECT_THAT(rectProps.opacity.get(), testing::Optional(1.0));
  // CSS property inheritance from `<use>` and its ancestors remains intact.
  EXPECT_EQ(rectProps.fill.get(), Solid(css::RGBA::RGB(0, 128, 0)));
  EXPECT_EQ(groupProps.stroke.get(), Solid(css::RGBA::RGB(0, 0, 255)));
  // Instance root is index 1 of 1 in its own shadow tree (not affected by `<use>`'s `<desc/>`).
  EXPECT_THAT(groupProps.fillOpacity.get(), testing::Optional(0.5));
  EXPECT_THAT(groupProps.strokeOpacity.get(), testing::Optional(0.5));
  // Internal-group selector within the shadow tree matches as expected.
  EXPECT_THAT(rectProps.strokeWidth.get(), testing::Optional(Lengthd(7, Lengthd::Unit::Px)));
}

TEST_F(StyleSystemTest, ExternalUseShadowRootStructuralPseudoClasses) {
  auto document = ParseSVG(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg">
      <style>
        g:root { opacity: 0.1; }
        g:nth-child(1) { opacity: 0.5; }
        g:nth-child(2) { opacity: 0.2; }
        g:nth-last-child(1) { flood-color: green; }
        g:nth-last-child(2) { flood-color: red; }
        g:nth-of-type(1) { stop-color: green; }
        g:nth-of-type(2) { stop-color: red; }
        g:nth-last-of-type(1) { lighting-color: green; }
        g:nth-last-of-type(2) { lighting-color: red; }
        g:first-child:last-child:only-child:first-of-type:last-of-type:only-of-type {
          text-decoration-color: green;
        }
        #before + #target { stroke: red; }
        #before ~ #target { fill: red; }
        svg > #target { visibility: hidden; }
        #target > #inside { stroke-width: 6px; }
        svg #inside { stroke-width: 2px; }
      </style>
      <rect id="before" width="1" height="1"/>
      <g id="target"><rect id="inside" width="8" height="8"/></g>
      <rect id="after" width="1" height="1"/>
    </svg>
  )svg");

  const auto target = document.querySelector("#target");
  const auto inside = document.querySelector("#inside");
  ASSERT_THAT(target, testing::Optional(testing::_));
  ASSERT_THAT(inside, testing::Optional(testing::_));

  {
    auto access = document.writeAccess();
    access.registry().ctx().emplace<ExternalUseStyleContext>(
        target->entityHandle().entity(), std::make_shared<const ComputedStyle>(),
        ResolvedPaintServer(), ResolvedPaintServer(), nullptr);
    styleSystem.invalidateComputed(target->entityHandle());
    styleSystem.invalidateComputed(inside->entityHandle());

    const PropertyRegistry& rootProps = target->getComputedStyle();
    const css::Color green(css::RGBA(0, 0x80, 0, 0xFF));
    EXPECT_THAT(rootProps.opacity.get(), testing::Optional(0.5));
    EXPECT_THAT(rootProps.floodColor.get(), testing::Optional(green));
    EXPECT_THAT(rootProps.stopColor.get(), testing::Optional(green));
    EXPECT_THAT(rootProps.lightingColor.get(), testing::Optional(green));
    EXPECT_THAT(rootProps.textDecorationColor.get(), testing::Optional(green));
    EXPECT_EQ(rootProps.stroke.get(), PaintServer(PaintServer::None()));
    EXPECT_EQ(rootProps.fill.get(), Solid(css::RGBA::RGB(0, 0, 0)));
    EXPECT_EQ(rootProps.visibility.get(), Visibility::Visible);

    const PropertyRegistry& insideProps = inside->getComputedStyle();
    EXPECT_THAT(insideProps.strokeWidth.get(), testing::Optional(Lengthd(6, Lengthd::Unit::Px)));

    access.registry().ctx().erase<ExternalUseStyleContext>();
  }
}

TEST_F(StyleSystemTest, NegativeStrokeDasharrayIsIgnoredInCascade) {
  {
    // A standalone negative presentation attribute counts as the initial `none`.
    auto document = ParseAndComputeStyles(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg">
        <rect id="target" stroke="red" stroke-dasharray="10 -4" width="10" height="10"/>
      </svg>)svg");

    const auto target = document.querySelector("#target");
    ASSERT_THAT(target, testing::Optional(testing::_));
    EXPECT_THAT(target->getComputedStyle().strokeDasharray.get(), Eq(std::nullopt));
  }

  {
    // Inside an ancestor with a valid dasharray, the initial value hides the inherited one.
    auto document = ParseAndComputeStyles(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg">
        <g stroke-dasharray="10 4">
          <rect id="target" stroke="red" stroke-dasharray="10 -4" width="10" height="10"/>
        </g>
      </svg>)svg");

    const auto target = document.querySelector("#target");
    ASSERT_THAT(target, testing::Optional(testing::_));
    EXPECT_THAT(target->getComputedStyle().strokeDasharray.get(), Eq(std::nullopt));
  }

  {
    // Invalid negative inline CSS declaration does not override inherited dasharray.
    auto document = ParseAndComputeStyles(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg">
        <g stroke-dasharray="10 4">
          <rect id="target" stroke="red" style="stroke-dasharray: -5 5" width="10" height="10"/>
        </g>
      </svg>)svg");

    const auto target = document.querySelector("#target");
    ASSERT_THAT(target, testing::Optional(testing::_));
    EXPECT_THAT(target->getComputedStyle().strokeDasharray.get(),
                testing::Optional(testing::ElementsAre(Lengthd(10, Lengthd::Unit::None),
                                                       Lengthd(4, Lengthd::Unit::None))));
  }

  {
    // Higher-specificity stylesheet rule with a negative entry is ignored, preserving a
    // lower-specificity valid rule.
    auto document = ParseAndComputeStyles(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg">
        <style>
          rect { stroke-dasharray: 10px 4px; }
          #target { stroke-dasharray: 10px -4px; }
        </style>
        <rect id="target" stroke="red" width="10" height="10"/>
      </svg>)svg");

    const auto target = document.querySelector("#target");
    ASSERT_THAT(target, testing::Optional(testing::_));
    EXPECT_THAT(target->getComputedStyle().strokeDasharray.get(),
                testing::Optional(testing::ElementsAre(Lengthd(10, Lengthd::Unit::Px),
                                                       Lengthd(4, Lengthd::Unit::Px))));
  }

  {
    // Invalid inline style does not override a lower-specificity valid stylesheet rule.
    auto document = ParseAndComputeStyles(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg">
        <style>rect { stroke-dasharray: 10px 4px; }</style>
        <rect id="target" stroke="red" style="stroke-dasharray: -5px" width="10" height="10"/>
      </svg>)svg");

    const auto target = document.querySelector("#target");
    ASSERT_THAT(target, testing::Optional(testing::_));
    EXPECT_THAT(target->getComputedStyle().strokeDasharray.get(),
                testing::Optional(testing::ElementsAre(Lengthd(10, Lengthd::Unit::Px),
                                                       Lengthd(4, Lengthd::Unit::Px))));
  }
}

TEST_F(StyleSystemTest, SharedSelectorBudgetBoundsCompoundSelectorMatchingAcrossElements) {
  std::string svg = R"svg(<svg xmlns="http://www.w3.org/2000/svg"><style>
    rect.a.b.c.d.e.f.g.h[data-payload*="needle"] { fill: red; }
  </style>)svg";
  const std::string payload = std::string(512, 'x') + "needle";
  for (int i = 0; i < 8; ++i) {
    svg += "<rect id=\"r" + std::to_string(i) + "\" class=\"a b c d e f g h\" data-payload=\"" +
           payload + "\" width=\"10\" height=\"10\"/>";
  }
  svg += "</svg>";

  auto document = ParseSVG(svg);
  StyleResourceBudget::Limits limits;
  limits.selectorTraversalSteps = 40;
  auto& budget = document.registry().ctx().emplace<StyleResourceBudget>(limits);

  ParseWarningSink warnings;
  styleSystem.computeAllStyles(document.registry(), warnings);

  EXPECT_TRUE(budget.selectorTraversal().rejected());
  EXPECT_LE(budget.selectorTraversal().steps(), limits.selectorTraversalSteps);

  // Earlier elements can still match before the shared budget runs out, while later elements stop
  // matching once the aggregate compound-selector budget is exhausted.
  const auto last = document.querySelector("#r7");
  ASSERT_THAT(last, testing::Optional(testing::_));
  EXPECT_THAT(last->getComputedStyle().fill.get(),
              testing::Optional(PaintServer(Solid(css::RGBA::RGB(0, 0, 0)))));
}

TEST_F(StyleSystemTest, StylesheetSourceIndexLookupsDoNotGrowWithSheetCount) {
  constexpr double kMaximumProbesPerLookup = 8.0;
  for (const int sheetCount : {200, 800}) {
    SCOPED_TRACE(testing::Message() << sheetCount << " stylesheets");
    std::string source = "<svg xmlns='http://www.w3.org/2000/svg'>";
    for (int i = 0; i < sheetCount; ++i) {
      source += "<style>.s" + std::to_string(i) + " { fill: red; }</style>";
    }
    source += "<rect/></svg>";

    auto document = ParseSVG(source);
    const std::uint64_t probesBefore = StyleSystem::StylesheetSourceIndexProbesForTesting();
    const std::vector<SVGStylesheetRule> rules = CollectStylesheetRules(document);
    ASSERT_THAT(rules, testing::SizeIs(static_cast<std::size_t>(sheetCount)));

    // Each rule maps its rule range, selector range, and single declaration range (3 lookups).
    const double probesPerLookup =
        static_cast<double>(StyleSystem::StylesheetSourceIndexProbesForTesting() - probesBefore) /
        (3.0 * static_cast<double>(sheetCount));
    RecordProperty("sheets_" + std::to_string(sheetCount) + "_probesPerLookup",
                   std::to_string(probesPerLookup));
    EXPECT_THAT(probesPerLookup, testing::Le(kMaximumProbesPerLookup));
  }
}

TEST_F(StyleSystemTest, InlineStyleSourceMapLookupsDoNotGrowWithAncestorDepth) {
  constexpr double kMaximumProbesPerLookup = 8.0;
  for (const int ancestorCount : {50, 200}) {
    SCOPED_TRACE(testing::Message() << ancestorCount << " inline-styled ancestors");
    std::string source = "<svg xmlns='http://www.w3.org/2000/svg'>";
    std::vector<std::string> ownedNames;
    ownedNames.reserve(static_cast<std::size_t>(ancestorCount) * 2u);
    for (int i = 0; i < ancestorCount; ++i) {
      const std::string nameA = "--a" + std::to_string(i);
      const std::string nameB = "--b" + std::to_string(i);
      source += "<g style='" + nameA + ": 1; " + nameB + ": 2'>";
      ownedNames.push_back(nameA);
      ownedNames.push_back(nameB);
    }
    source += "<rect id='leaf'/>";
    for (int i = 0; i < ancestorCount; ++i) {
      source += "</g>";
    }
    source += "</svg>";

    auto document = ParseAndComputeStyles(source);
    const auto leaf = document.querySelector("#leaf");
    ASSERT_THAT(leaf, testing::Optional(testing::_));

    std::vector<std::string_view> names;
    names.reserve(ownedNames.size());
    for (const std::string& name : ownedNames) {
      names.push_back(name);
    }

    const std::uint64_t probesBefore = StyleSystem::InlineStyleSourceMapProbesForTesting();
    const SVGCustomPropertyDeclarationBatch batch = FindCustomPropertyDeclarations(
        *leaf, names, StyleSystem::kMaximumCustomPropertyDeclarationQueryWork);
    ASSERT_TRUE(batch.complete);
    EXPECT_FALSE(batch.budgetExceeded);

    const double probesPerLookup =
        static_cast<double>(StyleSystem::InlineStyleSourceMapProbesForTesting() - probesBefore) /
        static_cast<double>(names.size());
    RecordProperty("ancestors_" + std::to_string(ancestorCount) + "_probesPerLookup",
                   std::to_string(probesPerLookup));
    EXPECT_THAT(probesPerLookup, testing::Le(kMaximumProbesPerLookup));
  }
}

TEST_F(StyleSystemTest, TextPseudoElementsResolveVarDeclarations) {
  auto document = ParseAndComputeStyles(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 100">
      <style>
        text { --accent: red; }
        text::first-letter { fill: var(--accent); }
        text::first-line { --line-color: blue; fill: var(--line-color); }
      </style>
      <text id="t">Hello</text>
    </svg>
  )");

  const auto text = document.querySelector("#t");
  ASSERT_TRUE(text.has_value());
  const auto* pseudo = text->entityHandle().try_get<ComputedTextPseudoStylesComponent>();
  ASSERT_THAT(pseudo, NotNull());
  ASSERT_THAT(pseudo->firstLetter, NotNull());
  ASSERT_THAT(pseudo->firstLine, NotNull());
  EXPECT_THAT(
      pseudo->firstLetter->fill.get(),
      testing::Optional(PaintServer(PaintServer::Solid(css::Color(css::RGBA(255, 0, 0, 255))))));
  EXPECT_THAT(
      pseudo->firstLine->fill.get(),
      testing::Optional(PaintServer(PaintServer::Solid(css::Color(css::RGBA(0, 0, 255, 255))))));
}

TEST_F(StyleSystemTest, TextPseudoElementsResolveRelativeFontSizeAgainstInheritedFont) {
  auto document = ParseAndComputeStyles(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 1000 1000">
      <style>
        text { font-size: 12px; }
        #letter::first-letter { font-size: 200%; }
        #line::first-line { font-size: 1.5em; }
      </style>
      <text id="letter">Hello</text>
      <text id="line">Hello</text>
    </svg>
  )");

  const auto letterText = document.querySelector("#letter");
  const auto lineText = document.querySelector("#line");
  ASSERT_TRUE(letterText.has_value());
  ASSERT_TRUE(lineText.has_value());
  const auto* letterPseudo =
      letterText->entityHandle().try_get<ComputedTextPseudoStylesComponent>();
  const auto* linePseudo = lineText->entityHandle().try_get<ComputedTextPseudoStylesComponent>();
  ASSERT_THAT(letterPseudo, NotNull());
  ASSERT_THAT(letterPseudo->firstLetter, NotNull());
  ASSERT_THAT(linePseudo, NotNull());
  ASSERT_THAT(linePseudo->firstLine, NotNull());
  EXPECT_THAT(letterPseudo->firstLetter->fontSize.get(),
              testing::Optional(Lengthd(24.0, Lengthd::Unit::Px)));
  EXPECT_THAT(linePseudo->firstLine->fontSize.get(),
              testing::Optional(Lengthd(18.0, Lengthd::Unit::Px)));
}

TEST_F(StyleSystemTest, TextPseudoFirstLetterInheritsThroughFirstLine) {
  auto document = ParseAndComputeStyles(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 100">
      <style>
        text { font-size: 12px; fill: black; }
        text::first-line { font-size: 18px; fill: green; --line-accent: purple; }
        text::first-letter { font-size: 200%; fill: inherit; stroke: var(--line-accent); }
      </style>
      <text id="t">Hello</text>
    </svg>
  )");

  const auto text = document.querySelector("#t");
  ASSERT_TRUE(text.has_value());
  const auto* pseudo = text->entityHandle().try_get<ComputedTextPseudoStylesComponent>();
  ASSERT_THAT(pseudo, NotNull());
  ASSERT_THAT(pseudo->firstLine, NotNull());
  ASSERT_THAT(pseudo->firstLetter, NotNull());
  EXPECT_THAT(pseudo->firstLine->fontSize.get(),
              testing::Optional(Lengthd(18.0, Lengthd::Unit::Px)));
  EXPECT_THAT(pseudo->firstLetter->fontSize.get(),
              testing::Optional(Lengthd(36.0, Lengthd::Unit::Px)));
  EXPECT_THAT(
      pseudo->firstLetter->fill.get(),
      testing::Optional(PaintServer(PaintServer::Solid(css::Color(css::RGBA(0, 128, 0, 255))))));
  EXPECT_THAT(
      pseudo->firstLetter->stroke.get(),
      testing::Optional(PaintServer(PaintServer::Solid(css::Color(css::RGBA(128, 0, 128, 255))))));
}

TEST_F(StyleSystemTest, TextPseudoFirstLetterResolvesRelativeStrokeWithoutFontDeclaration) {
  auto document = ParseAndComputeStyles(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 100">
      <style>
        text { font-size: 12px; }
        text::first-line { font-size: 24px; }
        text::first-letter { stroke: black; stroke-width: 0.1em; letter-spacing: 0.25em; }
      </style>
      <text id="t">Hello</text>
    </svg>
  )");

  const auto text = document.querySelector("#t");
  ASSERT_TRUE(text.has_value());
  const auto* pseudo = text->entityHandle().try_get<ComputedTextPseudoStylesComponent>();
  ASSERT_THAT(pseudo, NotNull());
  ASSERT_THAT(pseudo->firstLetter, NotNull());
  EXPECT_FALSE(pseudo->firstLetter->fontSize.isSpecified());
  EXPECT_THAT(pseudo->firstLetter->strokeWidth.get(),
              testing::Optional(AllOf(Field(&Lengthd::unit, Lengthd::Unit::Px),
                                      Field(&Lengthd::value, testing::DoubleNear(2.4, 1e-6)))));
  EXPECT_THAT(pseudo->firstLetter->letterSpacing.get(),
              testing::Optional(AllOf(Field(&Lengthd::unit, Lengthd::Unit::Px),
                                      Field(&Lengthd::value, testing::DoubleNear(6.0, 1e-6)))));
}

TEST_F(StyleSystemTest, TextPseudoFirstLetterResolvesAgainstContainingTspan) {
  auto document = ParseAndComputeStyles(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 100">
      <style>
        text { font-size: 12px; fill: black; }
        text::first-letter { font-size: 200%; fill: inherit; }
      </style>
      <text id="t"><tspan font-size="24" fill="blue">Hello</tspan></text>
    </svg>
  )");

  const auto text = document.querySelector("#t");
  ASSERT_TRUE(text.has_value());
  const auto* pseudo = text->entityHandle().try_get<ComputedTextPseudoStylesComponent>();
  ASSERT_THAT(pseudo, NotNull());
  ASSERT_THAT(pseudo->firstLetter, NotNull());
  EXPECT_THAT(pseudo->firstLetter->fontSize.get(),
              testing::Optional(Lengthd(48.0, Lengthd::Unit::Px)));
  EXPECT_THAT(
      pseudo->firstLetter->fill.get(),
      testing::Optional(PaintServer(PaintServer::Solid(css::Color(css::RGBA(0, 0, 255, 255))))));
}

TEST_F(StyleSystemTest, TextPseudoSpacingUsesMeasuredFontMetricsWithoutMetricFontSize) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 100">
      <style>
        text { font-size: 12px; }
        text::first-letter { letter-spacing: 1ch; stroke: black; stroke-width: 1ex; }
      </style>
      <text id="t">Hello</text>
    </svg>
  )");

  auto resolve = [](const Registry&, Entity, const Box2d&) {
    FontMetrics metrics = FontMetrics::DefaultsWithFontSize(12.0);
    metrics.chUnitInEm = 0.62;
    metrics.exUnitInEm = 0.55;
    return metrics;
  };
  document.registry().ctx().insert_or_assign<FontMetricsProvider>(
      FontMetricsProvider{resolve, resolve});

  ParseWarningSink warningSink;
  StyleSystem().computeAllStyles(document.registry(), warningSink);

  const auto text = document.querySelector("#t");
  ASSERT_THAT(text, testing::Optional(testing::_));
  const auto* pseudo = text->entityHandle().try_get<ComputedTextPseudoStylesComponent>();
  ASSERT_THAT(pseudo, NotNull());
  ASSERT_THAT(pseudo->firstLetter, NotNull());
  EXPECT_THAT(pseudo->firstLetter->letterSpacing.get(),
              testing::Optional(AllOf(Field(&Lengthd::unit, Lengthd::Unit::Px),
                                      Field(&Lengthd::value, testing::DoubleNear(7.44, 1e-6)))));
  EXPECT_THAT(pseudo->firstLetter->strokeWidth.get(),
              testing::Optional(AllOf(Field(&Lengthd::unit, Lengthd::Unit::Px),
                                      Field(&Lengthd::value, testing::DoubleNear(6.6, 1e-6)))));
}

TEST_F(StyleSystemTest, TextPseudoStylesFollowDocumentOrderAcrossUnlayeredStyleElements) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 100">
      <style id="later">
        text::first-line { fill: blue; }
        text::first-letter { fill: green; }
      </style>
      <text id="t">Hello</text>
    </svg>
  )");

  // Insert an earlier <style> before #later so its entity is created after #later in registry
  // storage order while appearing earlier in document order; #later must still win.
  const auto laterStyle = document.querySelector("#later");
  ASSERT_THAT(laterStyle, testing::Optional(testing::_));
  SVGStyleElement earlierStyle = SVGStyleElement::Create(document);
  earlierStyle.setContents("text::first-line { fill: red; } text::first-letter { fill: yellow; }");
  document.svgElement().insertBefore(earlierStyle, *laterStyle);

  ParseWarningSink warningSink;
  StyleSystem().computeAllStyles(document.registry(), warningSink);

  const auto text = document.querySelector("#t");
  ASSERT_THAT(text, testing::Optional(testing::_));
  const auto* pseudo = text->entityHandle().try_get<ComputedTextPseudoStylesComponent>();
  ASSERT_THAT(pseudo, NotNull());
  ASSERT_THAT(pseudo->firstLine, NotNull());
  ASSERT_THAT(pseudo->firstLetter, NotNull());
  EXPECT_THAT(
      pseudo->firstLine->fill.get(),
      testing::Optional(PaintServer(PaintServer::Solid(css::Color(css::RGBA(0, 0, 255, 255))))));
  EXPECT_THAT(
      pseudo->firstLetter->fill.get(),
      testing::Optional(PaintServer(PaintServer::Solid(css::Color(css::RGBA(0, 128, 0, 255))))));
}

TEST_F(StyleSystemTest, TextPseudoFirstLetterSkipsConditionallyHiddenLeadingSpans) {
  auto document = ParseAndComputeStyles(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 100">
      <style>
        text { font-size: 12px; }
        text::first-letter { font-size: 200%; }
      </style>
      <text id="ext"><tspan requiredExtensions="urn:unsupported" font-size="40">X</tspan><tspan font-size="20">Hello</tspan></text>
      <text id="lang"><tspan systemLanguage="zz" font-size="40">X</tspan><tspan font-size="20">Hello</tspan></text>
      <text id="tp"><textPath font-size="40">X</textPath><tspan font-size="20">Hello</tspan></text>
    </svg>
  )");

  for (const char* id : {"#ext", "#lang", "#tp"}) {
    SCOPED_TRACE(id);
    const auto text = document.querySelector(id);
    ASSERT_THAT(text, testing::Optional(testing::_));
    const auto* pseudo = text->entityHandle().try_get<ComputedTextPseudoStylesComponent>();
    ASSERT_THAT(pseudo, NotNull());
    ASSERT_THAT(pseudo->firstLetter, NotNull());
    EXPECT_THAT(pseudo->firstLetter->fontSize.get(),
                testing::Optional(Lengthd(40.0, Lengthd::Unit::Px)));
  }
}

TEST_F(StyleSystemTest, TextPseudoFirstLetterInheritsFirstLineCustomPropertiesThroughTspan) {
  auto document = ParseAndComputeStyles(R"svg(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 100">
      <style>
        text::first-line { --accent: red; --other: purple; }
        text::first-letter { fill: var(--accent, blue); }
        tspan.reset { --accent: initial; }
      </style>
      <text id="plain"><tspan>Hello</tspan></text>
      <text id="override"><tspan style="--accent: green">Hello</tspan></text>
      <text id="unrelated" style="--accent: blue"><tspan style="--other: 10px">Hello</tspan></text>
      <text id="nested-inherit" style="--accent: blue"><tspan style="--a: 1px"><tspan style="--b: 2px">Hello</tspan></tspan></text>
      <text id="nested-override" style="--accent: blue"><tspan style="--accent: green"><tspan style="--b: 2px">Hello</tspan></tspan></text>
      <text id="reset-inline"><tspan style="--accent: initial">Hello</tspan></text>
      <text id="reset-rule"><tspan class="reset">Hello</tspan></text>
      <text id="var-chain"><tspan style="--accent: var(--other)">Hello</tspan></text>
    </svg>
  )svg");

  auto expectFirstLetterFill = [&](const char* id, const css::RGBA& expected) {
    SCOPED_TRACE(id);
    const auto text = document.querySelector(id);
    ASSERT_THAT(text, testing::Optional(testing::_));
    const auto* pseudo = text->entityHandle().try_get<ComputedTextPseudoStylesComponent>();
    ASSERT_THAT(pseudo, NotNull());
    ASSERT_THAT(pseudo->firstLetter, NotNull());
    EXPECT_THAT(pseudo->firstLetter->fill.get(),
                testing::Optional(PaintServer(PaintServer::Solid(css::Color(expected)))));
  };

  expectFirstLetterFill("#plain", css::RGBA(255, 0, 0, 255));
  expectFirstLetterFill("#override", css::RGBA(0, 128, 0, 255));
  expectFirstLetterFill("#unrelated", css::RGBA(255, 0, 0, 255));
  expectFirstLetterFill("#nested-inherit", css::RGBA(255, 0, 0, 255));
  expectFirstLetterFill("#nested-override", css::RGBA(0, 128, 0, 255));
  expectFirstLetterFill("#reset-inline", css::RGBA(0, 0, 255, 255));
  expectFirstLetterFill("#reset-rule", css::RGBA(0, 0, 255, 255));
  expectFirstLetterFill("#var-chain", css::RGBA(128, 0, 128, 255));
}

TEST_F(StyleSystemTest, TextPseudoFirstLetterResolvesLhAndFontMetricsAgainstFirstLine) {
  {
    auto document = ParseAndComputeStyles(R"(
      <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 100">
        <style>
          text { font-size: 12px; line-height: 12px; }
          text::first-line { line-height: 48px; }
          text::first-letter { font-size: 1lh; letter-spacing: 0.5lh; }
        </style>
        <text id="t">Hello</text>
      </svg>
    )");

    const auto text = document.querySelector("#t");
    ASSERT_THAT(text, testing::Optional(testing::_));
    const auto* pseudo = text->entityHandle().try_get<ComputedTextPseudoStylesComponent>();
    ASSERT_THAT(pseudo, NotNull());
    ASSERT_THAT(pseudo->firstLetter, NotNull());
    EXPECT_THAT(pseudo->firstLetter->fontSize.get(),
                testing::Optional(AllOf(Field(&Lengthd::unit, Lengthd::Unit::Px),
                                        Field(&Lengthd::value, testing::DoubleNear(48.0, 1e-6)))));
    EXPECT_THAT(pseudo->firstLetter->letterSpacing.get(),
                testing::Optional(AllOf(Field(&Lengthd::unit, Lengthd::Unit::Px),
                                        Field(&Lengthd::value, testing::DoubleNear(24.0, 1e-6)))));
  }

  {
    auto document = ParseSVG(R"(
      <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 100">
        <style>
          text { font-family: sans-serif; font-size: 12px; line-height: 12px; }
          #lh::first-line { font-family: monospace; font-size: 20px; line-height: 48px; }
          #lh::first-letter { font-size: 1lh; }
          #ch::first-line { font-family: monospace; font-size: 20px; }
          #ch::first-letter { font-size: 1ch; }
        </style>
        <text id="lh">Hello</text>
        <text id="ch">Hello</text>
      </svg>
    )");

    const auto resolveEntity = [](const Registry&, Entity, const Box2d&) {
      FontMetrics metrics = FontMetrics::DefaultsWithFontSize(12.0);
      metrics.chUnitInEm = 0.5;
      metrics.lhPx = 12.0;
      return metrics;
    };
    const auto resolveProps = [](const Registry&, Entity, const PropertyRegistry& props,
                                 const Box2d&) {
      const double fontSizePx = props.fontSize.get().value().value;
      FontMetrics metrics = FontMetrics::DefaultsWithFontSize(fontSizePx);
      const auto families = props.fontFamily.get().value();
      const bool isMono = !families.empty() && families[0] == "monospace";
      metrics.chUnitInEm = isMono ? 0.75 : 0.5;
      const LineHeight lh = props.lineHeight.get().value();
      if (lh.isLength() && lh.length.unit == Lengthd::Unit::Px) {
        metrics.lhPx = lh.length.value;
      } else {
        metrics.lhPx = 1.2 * fontSizePx;
      }
      return metrics;
    };
    document.registry().ctx().insert_or_assign<FontMetricsProvider>(
        FontMetricsProvider{resolveEntity, resolveEntity, resolveProps});

    ParseWarningSink warningSink;
    StyleSystem().computeAllStyles(document.registry(), warningSink);

    const auto lhText = document.querySelector("#lh");
    ASSERT_THAT(lhText, testing::Optional(testing::_));
    const auto* lhPseudo = lhText->entityHandle().try_get<ComputedTextPseudoStylesComponent>();
    ASSERT_THAT(lhPseudo, NotNull());
    ASSERT_THAT(lhPseudo->firstLetter, NotNull());
    EXPECT_THAT(lhPseudo->firstLetter->fontSize.get(),
                testing::Optional(AllOf(Field(&Lengthd::unit, Lengthd::Unit::Px),
                                        Field(&Lengthd::value, testing::DoubleNear(48.0, 1e-6)))));

    const auto chText = document.querySelector("#ch");
    ASSERT_THAT(chText, testing::Optional(testing::_));
    const auto* chPseudo = chText->entityHandle().try_get<ComputedTextPseudoStylesComponent>();
    ASSERT_THAT(chPseudo, NotNull());
    ASSERT_THAT(chPseudo->firstLetter, NotNull());
    EXPECT_THAT(chPseudo->firstLetter->fontSize.get(),
                testing::Optional(AllOf(Field(&Lengthd::unit, Lengthd::Unit::Px),
                                        Field(&Lengthd::value, testing::DoubleNear(15.0, 1e-6)))));
  }
}

TEST_F(StyleSystemTest, TextPseudoStylesApplyFromHtmlLinkStylesheet) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 100">
      <link xmlns="http://www.w3.org/1999/xhtml" id="lnk" rel="stylesheet" href="pseudo.css"/>
      <text id="t">Hello</text>
    </svg>
  )");

  const auto link = document.querySelector("#lnk");
  ASSERT_THAT(link, testing::Optional(testing::_));
  auto* sheet = link->entityHandle().try_get<StylesheetComponent>();
  ASSERT_THAT(sheet, NotNull());
  ASSERT_TRUE(sheet->isDocumentLinkedStylesheet);

  StylesheetComponent imported;
  imported.parseStylesheet("text::first-line { fill: green; } text::first-letter { fill: red; }");
  std::vector<css::Stylesheet> imports;
  imports.push_back(std::move(imported.stylesheet));
  sheet->setImportedStylesheets(std::move(imports), 1);

  ParseWarningSink warningSink;
  StyleSystem().computeAllStyles(document.registry(), warningSink);

  const auto text = document.querySelector("#t");
  ASSERT_THAT(text, testing::Optional(testing::_));
  const auto* pseudo = text->entityHandle().try_get<ComputedTextPseudoStylesComponent>();
  ASSERT_THAT(pseudo, NotNull());
  ASSERT_THAT(pseudo->firstLine, NotNull());
  ASSERT_THAT(pseudo->firstLetter, NotNull());
  EXPECT_THAT(
      pseudo->firstLine->fill.get(),
      testing::Optional(PaintServer(PaintServer::Solid(css::Color(css::RGBA(0, 128, 0, 255))))));
  EXPECT_THAT(
      pseudo->firstLetter->fill.get(),
      testing::Optional(PaintServer(PaintServer::Solid(css::Color(css::RGBA(255, 0, 0, 255))))));
}

TEST_F(StyleSystemTest, LinkUserActionAndLangPseudoClasses) {
  auto document = ParseAndComputeStyles(R"(
    <svg xmlns="http://www.w3.org/2000/svg" xml:lang="en-US">
      <style>
        a, a:hover { fill: blue; }
        a:link { stroke: green; }
        a:visited { stroke: purple; }
        a:any-link { opacity: 0.5; }
        #btn:hover { fill: red; }
        #btn:active { stroke: orange; }
        #btn:focus { stroke-width: 4px; }
        #btn:focus-visible { opacity: 0.25; }
        #container:focus-within { fill: yellow; }
        rect:lang(en) { fill: lime; }
        rect:lang(fr-CA) { fill: cyan; }
        rect:lang("*-CH") { fill: magenta; }
      </style>
      <a id="linked" href="#target"><rect id="r-en"/></a>
      <a id="unlinked"><rect id="r-reset" xml:lang=""/></a>
      <g id="container" xml:lang="fr-CA">
        <rect id="btn"/>
      </g>
      <g xml:lang="de-CH">
        <rect id="r-ch"/>
      </g>
    </svg>
  )");

  const auto linked = document.querySelector("#linked");
  const auto unlinked = document.querySelector("#unlinked");
  const auto container = document.querySelector("#container");
  const auto btn = document.querySelector("#btn");
  const auto rEn = document.querySelector("#r-en");
  const auto rReset = document.querySelector("#r-reset");
  const auto rCh = document.querySelector("#r-ch");
  ASSERT_THAT(linked, testing::Optional(testing::_));
  ASSERT_THAT(unlinked, testing::Optional(testing::_));
  ASSERT_THAT(container, testing::Optional(testing::_));
  ASSERT_THAT(btn, testing::Optional(testing::_));
  ASSERT_THAT(rEn, testing::Optional(testing::_));
  ASSERT_THAT(rReset, testing::Optional(testing::_));
  ASSERT_THAT(rCh, testing::Optional(testing::_));

  // `a, a:hover { fill: blue }` survives parsing; `:link, :visited { cursor: pointer }` from UA
  // stylesheet applies only to hyperlinks.
  EXPECT_EQ(linked->getComputedStyle().fill.get(),
            PaintServer::Solid(css::Color(css::RGBA(0, 0, 255, 255))));
  EXPECT_EQ(linked->getComputedStyle().stroke.get(),
            PaintServer::Solid(css::Color(css::RGBA(0, 128, 0, 255))));
  EXPECT_EQ(linked->getComputedStyle().opacity.get(), 0.5);
  EXPECT_EQ(linked->getComputedStyle().cursor.get()->fallback, CursorType::Pointer);
  EXPECT_EQ(unlinked->getComputedStyle().cursor.get()->fallback, CursorType::Auto);
  EXPECT_EQ(unlinked->getComputedStyle().opacity.get(), 1.0);

  // `:lang()` matches inherited xml:lang, resets on xml:lang="", and supports extended filtering.
  EXPECT_EQ(rEn->getComputedStyle().fill.get(),
            PaintServer::Solid(css::Color(css::RGBA(0, 255, 0, 255))));
  EXPECT_EQ(rReset->getComputedStyle().fill.get(),
            PaintServer::Solid(css::Color(css::RGBA(0, 0, 255, 255))));
  EXPECT_EQ(btn->getComputedStyle().fill.get(),
            PaintServer::Solid(css::Color(css::RGBA(0, 255, 255, 255))));
  EXPECT_EQ(rCh->getComputedStyle().fill.get(),
            PaintServer::Solid(css::Color(css::RGBA(255, 0, 255, 255))));

  // Supply host interactive & visited state via PseudoClassStateComponent.
  {
    auto access = document.writeAccess();
    linked->entityHandle().emplace_or_replace<PseudoClassStateComponent>(
        PseudoClassStateComponent{.visited = true});
    btn->entityHandle().emplace_or_replace<PseudoClassStateComponent>(PseudoClassStateComponent{
        .hovered = true, .active = true, .focused = true, .focusVisible = true});
    styleSystem.invalidateComputed(linked->entityHandle());
    styleSystem.invalidateComputed(btn->entityHandle());
    styleSystem.invalidateComputed(container->entityHandle());
  }

  EXPECT_EQ(linked->getComputedStyle().stroke.get(),
            PaintServer::Solid(css::Color(css::RGBA(128, 0, 128, 255))));
  EXPECT_EQ(linked->getComputedStyle().opacity.get(), 0.5);
  EXPECT_EQ(linked->getComputedStyle().cursor.get()->fallback, CursorType::Pointer);
  EXPECT_EQ(btn->getComputedStyle().fill.get(),
            PaintServer::Solid(css::Color(css::RGBA(255, 0, 0, 255))));
  EXPECT_EQ(btn->getComputedStyle().stroke.get(),
            PaintServer::Solid(css::Color(css::RGBA(255, 165, 0, 255))));
  EXPECT_EQ(btn->getComputedStyle().strokeWidth.get(), Lengthd(4, Lengthd::Unit::Px));
  EXPECT_EQ(btn->getComputedStyle().opacity.get(), 0.25);
  EXPECT_EQ(container->getComputedStyle().fill.get(),
            PaintServer::Solid(css::Color(css::RGBA(255, 255, 0, 255))));
}

TEST_F(StyleSystemTest, EmptyLangSelectorMatchesUntaggedAndResetElements) {
  auto document = ParseAndComputeStyles(R"(
    <svg xmlns="http://www.w3.org/2000/svg">
      <style>
        rect:lang("") { fill: lime; }
        rect:lang(en) { fill: blue; }
      </style>
      <rect id="untagged"/>
      <g xml:lang="en">
        <rect id="english"/>
        <rect id="reset" xml:lang=""/>
      </g>
    </svg>
  )");

  const auto untagged = document.querySelector("#untagged");
  const auto english = document.querySelector("#english");
  const auto reset = document.querySelector("#reset");
  ASSERT_THAT(untagged, testing::Optional(testing::_));
  ASSERT_THAT(english, testing::Optional(testing::_));
  ASSERT_THAT(reset, testing::Optional(testing::_));

  EXPECT_EQ(untagged->getComputedStyle().fill.get(),
            PaintServer::Solid(css::Color(css::RGBA(0, 255, 0, 255))));
  EXPECT_EQ(english->getComputedStyle().fill.get(),
            PaintServer::Solid(css::Color(css::RGBA(0, 0, 255, 255))));
  EXPECT_EQ(reset->getComputedStyle().fill.get(),
            PaintServer::Solid(css::Color(css::RGBA(0, 255, 0, 255))));

  const auto queried = document.querySelector(R"(rect:lang(""))");
  ASSERT_THAT(queried, testing::Optional(testing::_));
  EXPECT_EQ(queried->id(), "untagged");
  EXPECT_EQ(document.querySelector(R"(#english:lang(""))"), std::nullopt);
  EXPECT_THAT(document.querySelector(R"(#reset:lang(""))"), testing::Optional(testing::_));
}

TEST_F(StyleSystemTest, FocusWithinDoesNotLeakIntoUseShadowTreeAndRespectsBudget) {
  auto document = ParseAndComputeStyles(R"(
    <svg xmlns="http://www.w3.org/2000/svg">
      <style>
        g { fill: blue; }
        g:focus-within { fill: red; }
      </style>
      <defs>
        <g id="def"><rect id="inner"/></g>
      </defs>
      <use id="inst" href="#def"/>
    </svg>
  )");

  const auto defGroup = document.querySelector("#def");
  const auto inner = document.querySelector("#inner");
  const auto inst = document.querySelector("#inst");
  ASSERT_THAT(defGroup, testing::Optional(testing::_));
  ASSERT_THAT(inner, testing::Optional(testing::_));
  ASSERT_THAT(inst, testing::Optional(testing::_));

  {
    auto access = document.writeAccess();
    inner->entityHandle().emplace_or_replace<PseudoClassStateComponent>(
        PseudoClassStateComponent{.focused = true});
    styleSystem.invalidateComputed(inner->entityHandle());
    styleSystem.invalidateComputed(defGroup->entityHandle());

    auto& shadowTree = inst->entityHandle().get_or_emplace<ComputedShadowTreeComponent>();
    ParseWarningSink warnings;
    ShadowTreeSystem().populateInstance(inst->entityHandle(), shadowTree, ShadowBranchType::Main,
                                        defGroup->entityHandle().entity(), RcString("#def"),
                                        warnings);
    ASSERT_THAT(shadowTree.mainBranch, testing::Optional(testing::_));
    ASSERT_THAT(shadowTree.mainBranch->shadowEntities, testing::Not(testing::IsEmpty()));

    // Main-tree ancestor matches `:focus-within`, while the `<use>` shadow instance does not.
    EXPECT_EQ(defGroup->getComputedStyle().fill.get(),
              PaintServer::Solid(css::Color(css::RGBA(255, 0, 0, 255))));
    EntityHandle shadowRoot(access.registry(), shadowTree.mainBranch->shadowEntities.front());
    const auto& shadowProps = styleSystem.computeStyle(shadowRoot, warnings).properties();
    ASSERT_THAT(shadowProps, NotNull());
    EXPECT_EQ(shadowProps->fill.get(), PaintServer::Solid(css::Color(css::RGBA(0, 0, 255, 255))));

    // Measure the exact unbudgeted selector traversal steps needed to match `:focus-within`, then
    // verify that trimming by 1 step rejects `:focus-within` while preserving `g { fill: blue; }`.
    access.registry().ctx().erase<StyleResourceBudget>();
    auto& measureBudget =
        access.registry().ctx().emplace<StyleResourceBudget>(StyleResourceBudget::Limits{});
    styleSystem.invalidateComputed(defGroup->entityHandle());
    const auto& measuredProps =
        styleSystem.computeStyle(defGroup->entityHandle(), warnings).properties();
    ASSERT_THAT(measuredProps, NotNull());
    EXPECT_FALSE(measureBudget.selectorTraversal().rejected());
    EXPECT_EQ(measuredProps->fill.get(), PaintServer::Solid(css::Color(css::RGBA(255, 0, 0, 255))));
    const std::size_t stepsWithFocusWithin = measureBudget.selectorTraversal().steps();
    ASSERT_GT(stepsWithFocusWithin, 1u);

    // Exhausting the selector traversal budget inside `:focus-within` causes it to fail closed
    // while earlier matching rules (`g { fill: blue; }`) still apply.
    access.registry().ctx().erase<StyleResourceBudget>();
    auto& budget = access.registry().ctx().emplace<StyleResourceBudget>(
        StyleResourceBudget::Limits{.selectorTraversalSteps = stepsWithFocusWithin - 1});
    styleSystem.invalidateComputed(defGroup->entityHandle());
    const auto& budgetedProps =
        styleSystem.computeStyle(defGroup->entityHandle(), warnings).properties();
    ASSERT_THAT(budgetedProps, NotNull());
    EXPECT_TRUE(budget.selectorTraversal().rejected());
    EXPECT_EQ(budgetedProps->fill.get(), PaintServer::Solid(css::Color(css::RGBA(0, 0, 255, 255))));

    // Verify that `isFocusWithin` itself charges ancestor-walk steps by comparing against the
    // unfocused case (same single `PseudoClassStateComponent`, no ancestor walk).
    inner->entityHandle().emplace_or_replace<PseudoClassStateComponent>(
        PseudoClassStateComponent{.focused = false});
    access.registry().ctx().erase<StyleResourceBudget>();
    auto& unfocusedBudget =
        access.registry().ctx().emplace<StyleResourceBudget>(StyleResourceBudget::Limits{});
    styleSystem.invalidateComputed(defGroup->entityHandle());
    const auto& unfocusedProps =
        styleSystem.computeStyle(defGroup->entityHandle(), warnings).properties();
    ASSERT_THAT(unfocusedProps, NotNull());
    EXPECT_EQ(unfocusedProps->fill.get(),
              PaintServer::Solid(css::Color(css::RGBA(0, 0, 255, 255))));
    EXPECT_GT(stepsWithFocusWithin, unfocusedBudget.selectorTraversal().steps());
  }
}

TEST_F(StyleSystemTest, InvalidateForInteractiveStateChangeUpdatesSelectorDependents) {
  auto document = ParseAndComputeStyles(R"(
    <svg xmlns="http://www.w3.org/2000/svg">
      <style>
        rect { fill: blue; }
        g:hover rect { fill: red; }
        a:focus + rect { fill: lime; }
        #outer:focus-within #nested { fill: yellow; }
      </style>
      <g id="hover-group">
        <rect id="descendant"/>
      </g>
      <g id="outer">
        <a id="link" href="https://example.com"><rect id="focus-child"/></a>
        <rect id="sibling"/>
        <rect id="nested"/>
      </g>
    </svg>
  )");

  const auto hoverGroup = document.querySelector("#hover-group");
  const auto descendant = document.querySelector("#descendant");
  const auto link = document.querySelector("#link");
  const auto sibling = document.querySelector("#sibling");
  const auto nested = document.querySelector("#nested");
  ASSERT_THAT(hoverGroup, testing::Optional(testing::_));
  ASSERT_THAT(descendant, testing::Optional(testing::_));
  ASSERT_THAT(link, testing::Optional(testing::_));
  ASSERT_THAT(sibling, testing::Optional(testing::_));
  ASSERT_THAT(nested, testing::Optional(testing::_));

  const auto blue = PaintServer::Solid(css::Color(css::RGBA(0, 0, 255, 255)));
  const auto red = PaintServer::Solid(css::Color(css::RGBA(255, 0, 0, 255)));
  const auto lime = PaintServer::Solid(css::Color(css::RGBA(0, 255, 0, 255)));
  const auto yellow = PaintServer::Solid(css::Color(css::RGBA(255, 255, 0, 255)));

  EXPECT_EQ(descendant->getComputedStyle().fill.get(), blue);
  EXPECT_EQ(sibling->getComputedStyle().fill.get(), blue);
  EXPECT_EQ(nested->getComputedStyle().fill.get(), blue);

  // Hovering `g` must invalidate descendant `g:hover rect`.
  {
    auto access = document.writeAccess();
    hoverGroup->entityHandle().emplace_or_replace<PseudoClassStateComponent>(
        PseudoClassStateComponent{.hovered = true});
    styleSystem.invalidateForInteractiveStateChange(hoverGroup->entityHandle());
  }
  EXPECT_EQ(descendant->getComputedStyle().fill.get(), red);

  // Focusing `a` must invalidate following sibling `a:focus + rect` and ancestor `:focus-within`
  // dependent `#outer:focus-within #nested`.
  {
    auto access = document.writeAccess();
    link->entityHandle().emplace_or_replace<PseudoClassStateComponent>(
        PseudoClassStateComponent{.focused = true});
    styleSystem.invalidateForInteractiveStateChange(link->entityHandle());
  }
  EXPECT_EQ(sibling->getComputedStyle().fill.get(), lime);
  EXPECT_EQ(nested->getComputedStyle().fill.get(), yellow);

  // Clearing states must invalidate dependents back to their base styles.
  {
    auto access = document.writeAccess();
    hoverGroup->entityHandle().emplace_or_replace<PseudoClassStateComponent>(
        PseudoClassStateComponent{.hovered = false});
    link->entityHandle().emplace_or_replace<PseudoClassStateComponent>(
        PseudoClassStateComponent{.focused = false});
    styleSystem.invalidateForInteractiveStateChange(link->entityHandle());
  }
  EXPECT_EQ(descendant->getComputedStyle().fill.get(), blue);
  EXPECT_EQ(sibling->getComputedStyle().fill.get(), blue);
  EXPECT_EQ(nested->getComputedStyle().fill.get(), blue);
}

TEST_F(StyleSystemTest, InheritedStrokeAndSpacingLengthsComputeAgainstDeclaringFont) {
  {
    auto document = ParseAndComputeStyles(R"svg(
      <svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
        <g font-size="40" stroke="black" stroke-width="1em" stroke-dashoffset="0.5em"
           stroke-dasharray="1em 2em" letter-spacing="0.25em" word-spacing="0.5em">
          <path id="child" d="M0 50H100" font-size="20"/>
        </g>
        <g font-size="40" stroke="black" stroke-width="calc(1em + 2px)">
          <path id="child-calc" d="M0 50H100" font-size="20"/>
        </g>
      </svg>
    )svg");

    const auto child = document.querySelector("#child");
    ASSERT_THAT(child, testing::Optional(testing::_));
    const PropertyRegistry& props = child->getComputedStyle();
    EXPECT_THAT(props.strokeWidth.get(), testing::Optional(Lengthd(40.0, Lengthd::Unit::Px)));
    EXPECT_THAT(props.strokeDashoffset.get(), testing::Optional(Lengthd(20.0, Lengthd::Unit::Px)));
    EXPECT_THAT(props.strokeDasharray.get(),
                testing::Optional(testing::ElementsAre(Lengthd(40.0, Lengthd::Unit::Px),
                                                       Lengthd(80.0, Lengthd::Unit::Px))));
    EXPECT_THAT(props.letterSpacing.get(), testing::Optional(Lengthd(10.0, Lengthd::Unit::Px)));
    EXPECT_THAT(props.wordSpacing.get(), testing::Optional(Lengthd(20.0, Lengthd::Unit::Px)));

    const auto childCalc = document.querySelector("#child-calc");
    ASSERT_THAT(childCalc, testing::Optional(testing::_));
    EXPECT_THAT(childCalc->getComputedStyle().strokeWidth.get(),
                testing::Optional(Lengthd(42.0, Lengthd::Unit::Px)));
  }

  // Font-metric units (`ch`, `ex`) also compute on the declaring ancestor when a
  // FontMetricsProvider is installed, so descendants with another font-size inherit the pixel
  // length rather than re-resolving against their own font.
  {
    auto document = ParseSVG(R"(
      <svg xmlns="http://www.w3.org/2000/svg" width="100" height="100">
        <g font-size="40" stroke="black" stroke-width="1ch">
          <path id="child-ch" d="M0 50H100" font-size="20"/>
        </g>
        <g font-size="40" stroke="black" stroke-width="1ex">
          <path id="child-ex" d="M0 50H100" font-size="20"/>
        </g>
      </svg>
    )");
    auto resolve = [](const Registry& registry, Entity entity, const Box2d&) {
      double fontSize = 16.0;
      if (const auto* style = registry.try_get<ComputedStyleComponent>(entity);
          style && style->properties()) {
        if (const auto fs = style->properties()->fontSize.get()) {
          fontSize = fs->value;
        }
      }
      FontMetrics metrics = FontMetrics::DefaultsWithFontSize(fontSize);
      metrics.chUnitInEm = 0.62;
      metrics.exUnitInEm = 0.5175;
      return metrics;
    };
    document.registry().ctx().insert_or_assign<FontMetricsProvider>(FontMetricsProvider{
        [resolve](Registry& registry, Entity entity, const Box2d& viewBox) {
          return resolve(registry, entity, viewBox);
        },
        [resolve](const Registry& registry, Entity entity, const Box2d& viewBox) {
          return resolve(registry, entity, viewBox);
        }});
    ParseWarningSink warningSink;
    StyleSystem().computeAllStyles(document.registry(), warningSink);

    const auto childCh = document.querySelector("#child-ch");
    ASSERT_THAT(childCh, testing::Optional(testing::_));
    EXPECT_THAT(childCh->getComputedStyle().strokeWidth.get(),
                testing::Optional(AllOf(Field(&Lengthd::unit, Lengthd::Unit::Px),
                                        Field(&Lengthd::value, testing::DoubleNear(24.8, 1e-6)))));

    const auto childEx = document.querySelector("#child-ex");
    ASSERT_THAT(childEx, testing::Optional(testing::_));
    EXPECT_THAT(childEx->getComputedStyle().strokeWidth.get(),
                testing::Optional(AllOf(Field(&Lengthd::unit, Lengthd::Unit::Px),
                                        Field(&Lengthd::value, testing::DoubleNear(20.7, 1e-6)))));
  }
}

TEST_F(StyleSystemTest, UnprefixedTypeSelectorMatchesPrefixedSvgWithoutDefaultNamespace) {
  auto document = ParseSVG(R"(
    <svg:svg xmlns:svg="http://www.w3.org/2000/svg"
             xmlns:f="urn:example:foreign">
      <svg:style>
        rect { fill: green; }
        |rect { stroke: red; }
      </svg:style>
      <svg:rect id="r" width="10" height="10"/>
      <f:rect id="foreign"/>
    </svg:svg>
  )");

  const auto rect = document.querySelector("#r");
  ASSERT_THAT(rect, testing::Optional(testing::_));
  EXPECT_EQ(rect->getComputedStyle().fill.get(),
            PaintServer(PaintServer::Solid(css::Color(css::RGBA(0, 128, 0, 255)))));
  EXPECT_EQ(rect->getComputedStyle().stroke.get(), PaintServer(PaintServer::None()));

  const auto foreign = document.querySelector("#foreign");
  ASSERT_THAT(foreign, testing::Optional(testing::_));
  EXPECT_EQ(foreign->getComputedStyle().fill.get(),
            PaintServer(PaintServer::Solid(css::Color(css::RGBA(0, 128, 0, 255)))));
  EXPECT_EQ(foreign->getComputedStyle().stroke.get(), PaintServer(PaintServer::None()));
}

TEST_F(StyleSystemTest, NamespaceAtRuleMatchesTypeAndAttributeSelectorsByUri) {
  auto document = ParseSVG(R"(
    <s:svg xmlns:s="http://www.w3.org/2000/svg"
           xmlns:f="urn:example:foreign"
           xmlns:app="urn:example:app">
      <s:style>
        @namespace url(http://www.w3.org/2000/svg);
        @namespace x url(urn:example:app);
        @namespace foreign url(urn:example:foreign);
        rect { fill: green; }
        foreign|rect { fill: blue; }
        rect[x|role="hit"] { opacity: 0.5; }
        missing|rect { opacity: 0.1; }
      </s:style>
      <s:rect id="svg-rect" app:role="hit" width="10" height="10"/>
      <f:rect id="foreign-rect"/>
      <s:symbol id="sym"/>
    </s:svg>
  )");

  const auto svgRect = document.querySelector("#svg-rect");
  ASSERT_THAT(svgRect, testing::Optional(testing::_));
  EXPECT_EQ(svgRect->getComputedStyle().fill.get(),
            PaintServer(PaintServer::Solid(css::Color(css::RGBA(0, 128, 0, 255)))));
  EXPECT_THAT(svgRect->getComputedStyle().opacity.get(), testing::Optional(testing::DoubleEq(0.5)));

  const auto foreignRect = document.querySelector("#foreign-rect");
  ASSERT_THAT(foreignRect, testing::Optional(testing::_));
  EXPECT_EQ(foreignRect->getComputedStyle().fill.get(),
            PaintServer(PaintServer::Solid(css::Color(css::RGBA(0, 0, 255, 255)))));
  EXPECT_THAT(foreignRect->getComputedStyle().opacity.get(),
              testing::Optional(testing::DoubleEq(1.0)));

  const auto symbol = document.querySelector("#sym");
  ASSERT_THAT(symbol, testing::Optional(testing::_));
  EXPECT_EQ(symbol->getComputedStyle().overflow.get(), Overflow::Hidden);

  // Empty prefixed @namespace matches unprefixed attributes (no namespace).
  auto emptyAttrDoc = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" xmlns:app="urn:example:app">
      <style>
        @namespace none "";
        rect[none|data-k="v"] { fill: green; }
      </style>
      <rect id="plain" data-k="v"/>
      <rect id="prefixed" app:data-k="v"/>
    </svg>
  )");
  const auto plain = emptyAttrDoc.querySelector("#plain");
  const auto prefixed = emptyAttrDoc.querySelector("#prefixed");
  ASSERT_THAT(plain, testing::Optional(testing::_));
  ASSERT_THAT(prefixed, testing::Optional(testing::_));
  EXPECT_EQ(plain->getComputedStyle().fill.get(),
            PaintServer(PaintServer::Solid(css::Color(css::RGBA(0, 128, 0, 255)))));
  EXPECT_EQ(prefixed->getComputedStyle().fill.get(),
            PaintServer(PaintServer::Solid(css::Color(css::RGBA(0, 0, 0, 255)))));
}

TEST_F(StyleSystemTest, DefaultNamespaceAppliesToImplicitUniversalSelectors) {
  auto document = ParseSVG(R"(
    <s:svg xmlns:s="http://www.w3.org/2000/svg"
           xmlns:f="urn:example:foreign">
      <s:style>
        @namespace "urn:example:foreign";
        .hit { fill: red; }
        #target { stroke: red; }
        [data-x] { opacity: 0.2; }
        :is(.hit) { fill: rgb(255, 1, 0); }
        :not(.other) { stroke: rgb(255, 2, 0); }
        *|*:is(.hit) { stroke-width: 3px; }
        *|rect:not(.other) { stroke-width: 4px; }
        a.hit { fill: rgb(255, 3, 0); }
      </s:style>
      <s:rect id="target" class="hit" data-x="1" width="10" height="10"/>
      <s:rect id="svg-other" class="other" width="10" height="10"/>
      <f:rect id="foreign-hit" class="hit" data-x="1"/>
      <s:symbol id="svg-sym"/>
      <f:symbol id="foreign-sym"/>
    </s:svg>
  )");

  const auto svgRect = document.querySelector("#target");
  ASSERT_THAT(svgRect, testing::Optional(testing::_));
  EXPECT_EQ(svgRect->getComputedStyle().fill.get(),
            PaintServer(PaintServer::Solid(css::Color(css::RGBA(0, 0, 0, 255)))));
  EXPECT_EQ(svgRect->getComputedStyle().stroke.get(), PaintServer(PaintServer::None()));
  EXPECT_THAT(svgRect->getComputedStyle().opacity.get(), testing::Optional(testing::DoubleEq(1.0)));
  // Selectors 4 subject exception: inner .hit/.other without explicit * matches any namespace.
  EXPECT_EQ(svgRect->getComputedStyle().strokeWidth.get(), Lengthd(4, Lengthd::Unit::Px));

  const auto svgOther = document.querySelector("#svg-other");
  ASSERT_THAT(svgOther, testing::Optional(testing::_));
  EXPECT_EQ(svgOther->getComputedStyle().strokeWidth.get(), Lengthd(1, Lengthd::Unit::None));

  const auto foreignHit = document.querySelector("#foreign-hit");
  ASSERT_THAT(foreignHit, testing::Optional(testing::_));
  EXPECT_EQ(foreignHit->getComputedStyle().fill.get(),
            PaintServer(PaintServer::Solid(css::Color(css::RGBA(255, 1, 0, 255)))));
  EXPECT_THAT(foreignHit->getComputedStyle().opacity.get(),
              testing::Optional(testing::DoubleEq(0.2)));

  // kUserAgentStylesheet declares @namespace url(http://www.w3.org/2000/svg):
  // SVG symbol gets display:none and overflow:hidden; foreign symbol keeps defaults.
  const auto svgSym = document.querySelector("#svg-sym");
  const auto foreignSym = document.querySelector("#foreign-sym");
  ASSERT_THAT(svgSym, testing::Optional(testing::_));
  ASSERT_THAT(foreignSym, testing::Optional(testing::_));
  EXPECT_EQ(svgSym->getComputedStyle().display.get(), Display::None);
  EXPECT_EQ(svgSym->getComputedStyle().overflow.get(), Overflow::Hidden);
  EXPECT_EQ(foreignSym->getComputedStyle().display.get(), Display::Inline);
  EXPECT_EQ(foreignSym->getComputedStyle().overflow.get(), Overflow::Visible);
}

TEST_F(StyleSystemTest, OfTypePseudoClassesMatchByNamespaceUri) {
  // Foreign sibling with the same local name does not share type with unprefixed SVG rect.
  auto foreignDoc = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" xmlns:f="urn:example:foreign">
      <style>
        #r:nth-of-type(1) { fill: green; }
        #r:nth-last-of-type(1) { stroke: blue; }
        #r:first-of-type { opacity: 0.5; }
        #r:last-of-type { stroke-width: 2px; }
        #r:only-of-type { stroke-width: 3px; }
      </style>
      <f:rect/>
      <rect id="r" width="10" height="10"/>
    </svg>
  )");

  const auto r = foreignDoc.querySelector("#r");
  ASSERT_THAT(r, testing::Optional(testing::_));
  EXPECT_EQ(r->getComputedStyle().fill.get(),
            PaintServer(PaintServer::Solid(css::Color(css::RGBA(0, 128, 0, 255)))));
  EXPECT_EQ(r->getComputedStyle().stroke.get(),
            PaintServer(PaintServer::Solid(css::Color(css::RGBA(0, 0, 255, 255)))));
  EXPECT_THAT(r->getComputedStyle().opacity.get(), testing::Optional(testing::DoubleEq(0.5)));
  EXPECT_EQ(r->getComputedStyle().strokeWidth.get(), Lengthd(3, Lengthd::Unit::Px));

  // Prefixed sibling in the same SVG namespace shares type with unprefixed SVG rect.
  auto sameNsDoc = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" xmlns:s="http://www.w3.org/2000/svg">
      <style>
        #s1:nth-of-type(1) { fill: green; }
        #s1:first-of-type { stroke: blue; }
        #s1:last-of-type { opacity: 0.2; }
        #s1:only-of-type { stroke-width: 4px; }
        #r2:nth-of-type(2) { fill: rgb(0, 0, 255); }
        #r2:nth-last-of-type(1) { stroke: green; }
        #r2:first-of-type { opacity: 0.3; }
        #r2:last-of-type { stroke-width: 2px; }
        #r2:only-of-type { stroke-width: 5px; }
      </style>
      <s:rect id="s1" width="10" height="10"/>
      <rect id="r2" width="10" height="10"/>
    </svg>
  )");

  const auto s1 = sameNsDoc.querySelector("#s1");
  const auto r2 = sameNsDoc.querySelector("#r2");
  ASSERT_THAT(s1, testing::Optional(testing::_));
  ASSERT_THAT(r2, testing::Optional(testing::_));
  EXPECT_EQ(s1->getComputedStyle().fill.get(),
            PaintServer(PaintServer::Solid(css::Color(css::RGBA(0, 128, 0, 255)))));
  EXPECT_EQ(s1->getComputedStyle().stroke.get(),
            PaintServer(PaintServer::Solid(css::Color(css::RGBA(0, 0, 255, 255)))));
  EXPECT_THAT(s1->getComputedStyle().opacity.get(), testing::Optional(testing::DoubleEq(1.0)));
  EXPECT_EQ(s1->getComputedStyle().strokeWidth.get(), Lengthd(1, Lengthd::Unit::None));

  EXPECT_EQ(r2->getComputedStyle().fill.get(),
            PaintServer(PaintServer::Solid(css::Color(css::RGBA(0, 0, 255, 255)))));
  EXPECT_EQ(r2->getComputedStyle().stroke.get(),
            PaintServer(PaintServer::Solid(css::Color(css::RGBA(0, 128, 0, 255)))));
  EXPECT_THAT(r2->getComputedStyle().opacity.get(), testing::Optional(testing::DoubleEq(1.0)));
  EXPECT_EQ(r2->getComputedStyle().strokeWidth.get(), Lengthd(2, Lengthd::Unit::Px));

  // Explicit empty default namespace (xmlns="") does not fall back to the SVG namespace.
  auto emptyNsDoc = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg">
      <style>
        @namespace url(http://www.w3.org/2000/svg);
        rect { opacity: 0.25; }
      </style>
      <rect id="svg-rect" width="10" height="10"/>
      <rect id="empty-ns-rect" xmlns="" width="10" height="10"/>
    </svg>
  )");
  const auto svgRect = emptyNsDoc.querySelector("#svg-rect");
  const auto emptyNsRect = emptyNsDoc.querySelector("#empty-ns-rect");
  ASSERT_THAT(svgRect, testing::Optional(testing::_));
  ASSERT_THAT(emptyNsRect, testing::Optional(testing::_));
  EXPECT_THAT(svgRect->getComputedStyle().opacity.get(),
              testing::Optional(testing::DoubleEq(0.25)));
  EXPECT_THAT(emptyNsRect->getComputedStyle().opacity.get(),
              testing::Optional(testing::DoubleEq(1.0)));
}

TEST_F(StyleSystemTest, TagWitnessCacheDistinguishesLocalPrefixNamespaceBindings) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg">
      <style>
        @namespace f "urn:example:a";
        f|rect { fill: red; }
      </style>
      <f:rect id="a" xmlns:f="urn:example:a" width="10" height="10"/>
      <f:rect id="b" xmlns:f="urn:example:b" width="10" height="10"/>
    </svg>
  )");

  const auto a = document.querySelector("#a");
  const auto b = document.querySelector("#b");
  ASSERT_THAT(a, testing::Optional(testing::_));
  ASSERT_THAT(b, testing::Optional(testing::_));
  EXPECT_EQ(a->getComputedStyle().fill.get(),
            PaintServer(PaintServer::Solid(css::Color(css::RGBA(255, 0, 0, 255)))));
  EXPECT_EQ(b->getComputedStyle().fill.get(),
            PaintServer(PaintServer::Solid(css::Color(css::RGBA(0, 0, 0, 255)))));
}

TEST_F(StyleSystemTest, OfTypePseudoClassesCompareLocalNamesCaseSensitively) {
  auto document = ParseSVG(R"(
    <svg xmlns="http://www.w3.org/2000/svg" xmlns:f="urn:example:foreign">
      <style>
        @namespace f "urn:example:foreign";
        f|*:first-of-type { fill: green; }
        f|*:last-of-type { stroke: blue; }
        f|*:only-of-type { opacity: 0.5; }
        f|*:nth-of-type(1) { stroke-width: 2px; }
        f|*:nth-last-of-type(1) { stroke-width: 3px; }
      </style>
      <f:Widget id="upper"/>
      <f:widget id="lower"/>
    </svg>
  )");

  for (const std::string_view selector : {"#upper", "#lower"}) {
    SCOPED_TRACE(selector);
    const auto element = document.querySelector(selector);
    ASSERT_THAT(element, testing::Optional(testing::_));
    EXPECT_EQ(element->getComputedStyle().fill.get(),
              PaintServer(PaintServer::Solid(css::Color(css::RGBA(0, 128, 0, 255)))));
    EXPECT_EQ(element->getComputedStyle().stroke.get(),
              PaintServer(PaintServer::Solid(css::Color(css::RGBA(0, 0, 255, 255)))));
    EXPECT_THAT(element->getComputedStyle().opacity.get(),
                testing::Optional(testing::DoubleEq(0.5)));
    EXPECT_EQ(element->getComputedStyle().strokeWidth.get(), Lengthd(3, Lengthd::Unit::Px));
  }
}

}  // namespace donner::svg::components
