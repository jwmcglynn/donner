#include "donner/svg/SVGStyleElement.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include "donner/base/ParseWarningSink.h"
#include "donner/base/tests/DomErrorTestUtils.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/SVGTitleElement.h"
#include "donner/svg/components/ParsedPayloadResourceBudget.h"
#include "donner/svg/components/StylesheetComponent.h"
#include "donner/svg/parser/SVGParser.h"

namespace donner::svg {
namespace {

std::string MakeManyRulesStylesheet(std::size_t ruleCount, std::string_view finalRule) {
  std::string css;
  css.reserve(ruleCount * 28 + finalRule.size());
  for (std::size_t i = 0; i < ruleCount; ++i) {
    css.append(".r");
    css.append(std::to_string(i));
    css.append(" { fill: red; }\n");
  }
  css.append(finalRule);
  return css;
}

TEST(SVGStyleElementTests, ContentsAreOnlyTheStylesheet) {
  SVGDocument document;
  SVGStyleElement style = SVGStyleElement::Create(document);
  EXPECT_THAT(style.contents(), testing::Eq(""));

  style.setContents("rect{}");
  SVGTitleElement title = SVGTitleElement::Create(document);
  EXPECT_THAT(title.setTextContent("a"), Succeeds());
  style.appendChild(title);
  EXPECT_THAT(style.contents(), testing::Eq("rect{}"));
  EXPECT_THAT(style.textContent(), testing::Eq("rect{}a"));

  style.setType("text/other");
  EXPECT_THAT(style.contents(), testing::Eq(""));
}

TEST(SVGStyleElementTests, DefaultsToCssType) {
  SVGDocument document;
  SVGStyleElement style = SVGStyleElement::Create(document);

  EXPECT_TRUE(style.isCssType());
}

/// The ids @p style's selectors name, in visit order; a case-insensitive one ends in " i".
std::vector<std::string> SelectorIds(const SVGStyleElement& style) {
  std::vector<std::string> ids;
  std::ignore = style.visitSelectorIds([&ids](const SVGStyleElement::SelectorId& selectorId) {
    ids.emplace_back(std::string(selectorId.id) + (selectorId.caseInsensitive ? " i" : ""));
    return true;
  });
  return ids;
}

TEST(SVGStyleElementTests, VisitSelectorIdsReadsParsedSelectorsOnly) {
  SVGDocument document;
  SVGStyleElement style = SVGStyleElement::Create(document);
  style.setContents(
      "/* #comment */ #subject { fill: red; } g > #ancestor rect { stroke: url(#declared); }\n"
      ":is(#inside) { fill: blue; } [title='#quoted'] { fill: green; }");

  // Comments, declarations and attribute-selector strings name no id.
  EXPECT_THAT(SelectorIds(style), ::testing::ElementsAre("ancestor", "inside", "subject"));

  int visited = 0;
  EXPECT_FALSE(style.visitSelectorIds(
      [&visited](const SVGStyleElement::SelectorId&) { return ++visited < 2; }));
  EXPECT_EQ(visited, 2) << "returning false stops the walk";

  style.setType("text/plain");
  style.setContents("#subject { fill: red; }");
  EXPECT_THAT(SelectorIds(style), ::testing::IsEmpty()) << "a non-CSS stylesheet names nothing";
}

TEST(SVGStyleElementTests, VisitSelectorIdsIncludesEqualityIdAttributeSelectors) {
  SVGDocument document;
  SVGStyleElement style = SVGStyleElement::Create(document);
  style.setContents(
      "#plain { fill: red } [id=\"quoted\"] { fill: red } rect[id=bare] { fill: red }\n"
      "[id=\"Mixed\" i] { fill: red } [ID=\"upper\"] { fill: red }\n"
      "[id^=\"prefix\"], [id$=suffix], [id*=sub], [id~=word], [id|=dash] { fill: red }\n"
      "[class=\"notid\"] { fill: red }");

  // `#id` selectors come first, then equality attribute literals; other operators are not ids.
  EXPECT_THAT(SelectorIds(style),
              ::testing::ElementsAre("plain", "Mixed i", "bare", "quoted", "upper"));
}

TEST(SVGStyleElementTests, VisitSelectorIdsIncludesLoadedImports) {
  SVGDocument document;
  SVGStyleElement style = SVGStyleElement::Create(document);
  style.setContents("@import 'theme.css'; #own { fill: red; }");
  EXPECT_THAT(SelectorIds(style), ::testing::ElementsAre("own")) << "the import has not loaded";

  // Install a loaded import the way the resource loader does, using a sheet parsed by another
  // style element.
  SVGStyleElement source = SVGStyleElement::Create(document);
  source.setContents("#imported { fill: blue; }");
  std::vector<css::Stylesheet> imported;
  imported.push_back(
      std::move(source.entityHandle().get<components::StylesheetComponent>().stylesheet));
  style.entityHandle().get<components::StylesheetComponent>().setImportedStylesheets(
      std::move(imported), /*generation=*/1, {{.importIndex = 0, .parentEntry = std::nullopt}});

  EXPECT_THAT(SelectorIds(style), ::testing::ElementsAre("imported", "own"));
}

TEST(SVGStyleElementTests, SetTypeControlsCssParsing) {
  SVGDocument document;
  SVGStyleElement style = SVGStyleElement::Create(document);

  style.setType("text/plain");
  EXPECT_FALSE(style.isCssType());

  style.setType("text/css");
  EXPECT_TRUE(style.isCssType());
}

TEST(SVGStyleElementTests, SetContentsOnlyParsesCssType) {
  SVGDocument document;
  SVGStyleElement style = SVGStyleElement::Create(document);

  style.setType("text/plain");
  style.setContents("rect { fill: red; }");
  auto& component = style.entityHandle().get<components::StylesheetComponent>();
  EXPECT_TRUE(component.stylesheet.rules().empty());

  style.setType("text/css");
  style.setContents("rect { fill: red; }");
  EXPECT_THAT(component.stylesheet.rules(), testing::SizeIs(1));
}

TEST(SVGStyleElementTests, SetContentsUpdatesParsedPayloadBudget) {
  ParseWarningSink warnings;
  auto parsed = parser::SVGParser::ParseSVG(
      R"(<svg xmlns="http://www.w3.org/2000/svg"><style>.a { fill: red }</style><rect class="z" width="4" height="4"/></svg>)",
      warnings);
  ASSERT_FALSE(parsed.hasError());
  SVGDocument document = std::move(parsed.result());

  auto styleElement = document.querySelector("style");
  ASSERT_TRUE(styleElement.has_value());
  SVGStyleElement style = styleElement->cast<SVGStyleElement>();

  const auto& budget = document.registry().ctx().get<components::ParsedPayloadResourceBudget>();
  const std::size_t initialBytes = budget.securityStats().stylesheetBytes;
  EXPECT_GT(initialBytes, 0u);
  const auto& component = style.entityHandle().get<components::StylesheetComponent>();

  const std::string largeCss = MakeManyRulesStylesheet(2000, ".z { fill: blue; }");
  style.setContents(largeCss);

  const auto& cssStats = component.stylesheet.securityStats();
  const std::optional<std::size_t> expectedProjected =
      components::ParsedPayloadResourceBudget::estimateProjectedContentBytes(largeCss.size(), 1);
  ASSERT_TRUE(expectedProjected.has_value());
  const std::optional<std::size_t> expectedBytes =
      components::ParsedPayloadResourceBudget::estimateStylesheetBytes(
          *expectedProjected, cssStats.componentValues, cssStats.declarations, cssStats.rules,
          component.selectorCacheBytes());
  ASSERT_TRUE(expectedBytes.has_value());
  EXPECT_EQ(budget.securityStats().stylesheetBytes, *expectedBytes);
  EXPECT_GT(budget.securityStats().stylesheetBytes, initialBytes);
  EXPECT_FALSE(budget.securityStats().rejected);

  // Replacing with a smaller stylesheet via setTextContent releases the excess charge.
  style.setTextContent(".z { fill: green; }");
  EXPECT_LT(budget.securityStats().stylesheetBytes, *expectedBytes);
  EXPECT_GT(budget.securityStats().stylesheetBytes, 0u);

  // Clearing the stylesheet releases its charge completely.
  style.setContents("");
  EXPECT_EQ(budget.securityStats().stylesheetBytes, 0u);
  EXPECT_THAT(component.stylesheet.rules(), testing::IsEmpty());
}

TEST(SVGStyleElementTests, SetContentsRefusesStylesheetExceedingBudget) {
  ParseWarningSink warnings;
  auto parsed = parser::SVGParser::ParseSVG(
      R"(<svg xmlns="http://www.w3.org/2000/svg"><style>.a { fill: red; }</style><rect class="z" width="4" height="4"/></svg>)",
      warnings);
  ASSERT_FALSE(parsed.hasError());
  SVGDocument document = std::move(parsed.result());

  auto styleElement = document.querySelector("style");
  ASSERT_TRUE(styleElement.has_value());
  SVGStyleElement style = styleElement->cast<SVGStyleElement>();

  // Install a lowered budget that fits the initial one-rule stylesheet but rejects a large one.
  auto& registry = document.registry();
  const std::size_t initialBytes =
      registry.ctx().get<components::ParsedPayloadResourceBudget>().securityStats().stylesheetBytes;
  ASSERT_GT(initialBytes, 0u);

  const std::size_t tightenedLimit = initialBytes + 4096;
  registry.ctx().erase<components::ParsedPayloadResourceBudget>();
  auto& budget = registry.ctx().emplace<components::ParsedPayloadResourceBudget>(
      components::ParsedPayloadResourceBudget::Limits{.maximumRetainedBytes = tightenedLimit});
  ASSERT_TRUE(budget.reserve(style.entityHandle().entity(), initialBytes,
                             components::ParsedPayloadResourceBudget::Category::Stylesheet));

  const std::string oversizedCss = MakeManyRulesStylesheet(200, ".z { fill: blue; }");
  style.setContents(oversizedCss);

  EXPECT_TRUE(budget.securityStats().rejected);
  EXPECT_EQ(budget.securityStats().rejectedReservations, 1u);
  EXPECT_EQ(budget.securityStats().stylesheetBytes, initialBytes);
  EXPECT_EQ(style.textContent(), RcString(".a { fill: red; }"));
  const auto& component = style.entityHandle().get<components::StylesheetComponent>();
  EXPECT_THAT(component.stylesheet.rules(), testing::SizeIs(1));
}

TEST(SVGStyleElementTests, StylesheetTypeReadsTheAttribute) {
  SVGDocument document;
  SVGStyleElement style = SVGStyleElement::Create(document);
  EXPECT_THAT(style.stylesheetType(), testing::Eq(""));

  style.setAttribute("type", "Text/CSS");
  EXPECT_THAT(style.stylesheetType(), testing::Eq("Text/CSS"));
  EXPECT_TRUE(style.isCssType());

  style.setType("text/plain");
  EXPECT_THAT(style.stylesheetType(), testing::Eq("text/plain"));
}

TEST(SVGStyleElementTests, MediaAndTitleReflectTheAttributes) {
  SVGDocument document;
  SVGStyleElement style = SVGStyleElement::Create(document);
  EXPECT_THAT(style.media(), testing::Eq(""));
  EXPECT_THAT(style.title(), testing::Eq(""));

  style.setMedia("print");
  style.setTitle("Night");
  EXPECT_THAT(style.media(), testing::Eq("print"));
  EXPECT_THAT(style.title(), testing::Eq("Night"));
  EXPECT_THAT(style.getAttribute("media"), testing::Optional(RcString("print")));
  EXPECT_THAT(style.getAttribute("title"), testing::Optional(RcString("Night")));

  style.setAttribute("media", "screen");
  EXPECT_THAT(style.media(), testing::Eq("screen"));
}

TEST(SVGStyleElementTests, DisabledNeedsACssStylesheet) {
  SVGDocument document;
  SVGStyleElement style = SVGStyleElement::Create(document);
  style.setContents("rect { fill: red; }");
  EXPECT_FALSE(style.disabled());

  style.setDisabled(true);
  EXPECT_TRUE(style.disabled());
  style.setDisabled(false);
  EXPECT_FALSE(style.disabled());

  style.setType("text/plain");
  style.setDisabled(true);
  EXPECT_FALSE(style.disabled());
  style.setType("text/css");
  EXPECT_FALSE(style.disabled());

  // The state belongs to the contents, which another type keeps.
  style.setDisabled(true);
  style.setType("text/plain");
  EXPECT_FALSE(style.disabled());
  style.setType("text/css");
  EXPECT_TRUE(style.disabled());
}

TEST(SVGStyleElementTests, EnablingCssTypeEnforcesParsedPayloadBudget) {
  const std::string css = MakeManyRulesStylesheet(20, "rect { fill: green; }");
  const std::string source =
      R"(<svg xmlns="http://www.w3.org/2000/svg"><style>)" + css + R"(</style><rect/></svg>)";
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  auto parsed = parser::SVGParser::ParseSVG(source, warnings);
  ASSERT_TRUE(parsed.hasResult());

  SVGDocument document = std::move(parsed.result());
  auto styleElement = document.querySelector("style");
  ASSERT_TRUE(styleElement.has_value());
  SVGStyleElement style = styleElement->cast<SVGStyleElement>();

  style.setType("text/plain");
  auto& registry = document.registry();
  registry.ctx().erase<components::ParsedPayloadResourceBudget>();
  auto& budget = registry.ctx().emplace<components::ParsedPayloadResourceBudget>(
      components::ParsedPayloadResourceBudget::Limits{.maximumRetainedBytes = 1024});

  const xml::ApplySourceEditResult result = document.setElementAttribute(style, "type", "text/css");
  ASSERT_TRUE(result.diagnostic.has_value());
  EXPECT_THAT(result.diagnostic->reason, testing::HasSubstr("parsed-payload budget"));
  EXPECT_TRUE(budget.securityStats().rejected);
  EXPECT_EQ(budget.securityStats().rejectedReservations, 1u);
  const auto* component = style.entityHandle().try_get<components::StylesheetComponent>();
  ASSERT_NE(component, nullptr);
  EXPECT_TRUE(component->stylesheet.rules().empty());
}

TEST(SVGStyleElementTests, NonCssSetContentsEnforcesParsedPayloadBudget) {
  SVGDocument document;
  SVGStyleElement style = SVGStyleElement::Create(document);
  style.setType("text/plain");
  style.setContents("initial");

  auto& registry = document.registry();
  const std::size_t initialBytes =
      registry.ctx().get<components::ParsedPayloadResourceBudget>().securityStats().stylesheetBytes;
  registry.ctx().erase<components::ParsedPayloadResourceBudget>();
  auto& budget = registry.ctx().emplace<components::ParsedPayloadResourceBudget>(
      components::ParsedPayloadResourceBudget::Limits{.maximumRetainedBytes = initialBytes + 64});
  ASSERT_TRUE(budget.reserve(style.entityHandle().entity(), initialBytes,
                             components::ParsedPayloadResourceBudget::Category::Stylesheet));

  const std::string oversized(256, 'x');
  style.setContents(oversized);

  EXPECT_TRUE(budget.securityStats().rejected);
  EXPECT_EQ(budget.securityStats().rejectedReservations, 1u);
  EXPECT_EQ(budget.securityStats().stylesheetBytes, initialBytes);
  EXPECT_EQ(style.textContent(), RcString("initial"));
}

TEST(SVGStyleElementTests, NonCssSetTextContentRetainsBudgetAcrossElements) {
  constexpr std::size_t kTextSize = 300;
  const std::optional<std::size_t> projected =
      components::ParsedPayloadResourceBudget::estimateProjectedContentBytes(kTextSize, 1);
  ASSERT_TRUE(projected.has_value());
  const std::optional<std::size_t> preflight =
      components::ParsedPayloadResourceBudget::estimateStylesheetPreflightBytes(kTextSize,
                                                                                *projected);
  ASSERT_TRUE(preflight.has_value());

  SVGDocument document;
  auto& registry = document.registry();
  registry.ctx().erase<components::ParsedPayloadResourceBudget>();
  auto& budget = registry.ctx().emplace<components::ParsedPayloadResourceBudget>(
      components::ParsedPayloadResourceBudget::Limits{.maximumRetainedBytes = *preflight});

  SVGStyleElement first = SVGStyleElement::Create(document);
  first.setType("text/plain");
  ASSERT_THAT(first.setTextContent(std::string(kTextSize, 'a')), Succeeds());
  const std::size_t afterFirst = budget.securityStats().stylesheetBytes;
  EXPECT_EQ(afterFirst, *projected);

  SVGStyleElement second = SVGStyleElement::Create(document);
  second.setType("text/plain");
  const auto result = second.setTextContent(std::string(kTextSize, 'b'));
  ASSERT_FALSE(result.has_value());
  EXPECT_EQ(budget.securityStats().stylesheetBytes, afterFirst);
  EXPECT_EQ(second.textContent(), RcString(""));
}

}  // namespace
}  // namespace donner::svg
