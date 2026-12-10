#include "donner/svg/SVGStyleElement.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "donner/base/ParseWarningSink.h"
#include "donner/svg/SVGDocument.h"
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

TEST(SVGStyleElementTests, DefaultsToCssType) {
  SVGDocument document;
  SVGStyleElement style = SVGStyleElement::Create(document);

  EXPECT_TRUE(style.isCssType());
}

TEST(SVGStyleElementTests, SelectorsNameIdReadsParsedSelectorsOnly) {
  SVGDocument document;
  SVGStyleElement style = SVGStyleElement::Create(document);
  style.setContents(
      "/* #comment */ #subject { fill: red; } g > #ancestor rect { stroke: url(#declared); }\n"
      ":is(#inside) { fill: blue; } [title='#quoted'] { fill: green; }");

  EXPECT_TRUE(style.selectorsNameId("subject"));
  EXPECT_TRUE(style.selectorsNameId("ancestor"));
  EXPECT_TRUE(style.selectorsNameId("inside"));
  EXPECT_FALSE(style.selectorsNameId("comment"));
  EXPECT_FALSE(style.selectorsNameId("declared")) << "a url() in a declaration is not a selector";
  EXPECT_FALSE(style.selectorsNameId("quoted"));
  EXPECT_FALSE(style.selectorsNameId("missing"));

  style.setType("text/plain");
  style.setContents("#subject { fill: red; }");
  EXPECT_FALSE(style.selectorsNameId("subject")) << "a non-CSS stylesheet names nothing";
}

TEST(SVGStyleElementTests, SelectorsNameIdIncludesLoadedImports) {
  SVGDocument document;
  SVGStyleElement style = SVGStyleElement::Create(document);
  style.setContents("@import 'theme.css'; #own { fill: red; }");
  EXPECT_FALSE(style.selectorsNameId("imported")) << "the import has not loaded";

  // Install a loaded import the way the resource loader does, using a sheet parsed by another
  // style element.
  SVGStyleElement source = SVGStyleElement::Create(document);
  source.setContents("#imported { fill: blue; }");
  std::vector<css::Stylesheet> imported;
  imported.push_back(
      std::move(source.entityHandle().get<components::StylesheetComponent>().stylesheet));
  style.entityHandle().get<components::StylesheetComponent>().setImportedStylesheets(
      std::move(imported), /*generation=*/1, {{.importIndex = 0, .parentEntry = std::nullopt}});

  EXPECT_TRUE(style.selectorsNameId("imported"));
  EXPECT_TRUE(style.selectorsNameId("own"));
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
  const std::uint64_t initialFontFaceRevision = component.fontFaceRevision;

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
  EXPECT_GT(component.fontFaceRevision, initialFontFaceRevision);
  EXPECT_FALSE(budget.securityStats().rejected);
  const std::uint64_t afterLargeRevision = component.fontFaceRevision;

  // Replacing with a smaller stylesheet via setTextContent releases the excess charge and
  // continues advancing fontFaceRevision monotonically.
  style.setTextContent(".z { fill: green; }");
  EXPECT_LT(budget.securityStats().stylesheetBytes, *expectedBytes);
  EXPECT_GT(budget.securityStats().stylesheetBytes, 0u);
  EXPECT_GT(component.fontFaceRevision, afterLargeRevision);
  const std::uint64_t afterSmallRevision = component.fontFaceRevision;

  // Clearing the stylesheet releases its charge completely and advances fontFaceRevision.
  style.setContents("");
  EXPECT_EQ(budget.securityStats().stylesheetBytes, 0u);
  EXPECT_GT(component.fontFaceRevision, afterSmallRevision);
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

}  // namespace
}  // namespace donner::svg
