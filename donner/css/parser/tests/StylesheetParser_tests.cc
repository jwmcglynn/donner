#include "donner/css/parser/StylesheetParser.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <array>
#include <initializer_list>
#include <memory>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include "donner/base/ParseWarningSink.h"
#include "donner/css/parser/RuleParser.h"
#include "donner/css/parser/tests/TokenTestUtils.h"
#include "donner/css/tests/SelectorTestUtils.h"

using testing::_;
using testing::AllOf;
using testing::ElementsAre;
using testing::ElementsAreArray;
using testing::Eq;
using testing::Field;
using testing::IsEmpty;
using testing::Pointee;
using testing::ResultOf;
using testing::VariantWith;

namespace donner::css::parser {

MATCHER_P2(SelectorRuleIs, selector, declarations, "") {
  return testing::ExplainMatchResult(selector, arg.selector, result_listener) &&
         testing::ExplainMatchResult(declarations, arg.declarations, result_listener);
}

std::string SourceText(std::string_view source, SourceRange range) {
  if (!range.start.offset.has_value() || !range.end.offset.has_value() ||
      *range.end.offset < *range.start.offset || *range.end.offset > source.size()) {
    return "<invalid source range>";
  }

  return std::string(source.substr(*range.start.offset, *range.end.offset - *range.start.offset));
}

auto SourceRangeTextIs(std::string_view source, std::string_view expectedText) {
  return ResultOf(
      "source text", [source](SourceRange range) { return SourceText(source, range); },
      Eq(std::string(expectedText)));
}

template <typename SourcesMatcher>
auto FontFaceIs(std::string_view familyName, SourcesMatcher sourcesMatcher) {
  return AllOf(Field("familyName", &FontFace::familyName, Eq(RcString(familyName))),
               Field("sources", &FontFace::sources, sourcesMatcher));
}

auto LocalFontSourceIs(std::string_view familyName) {
  return AllOf(
      Field("kind", &FontFaceSource::kind, FontFaceSource::Kind::Local),
      Field("payload", &FontFaceSource::payload, VariantWith<RcString>(Eq(RcString(familyName)))),
      Field("formatHint", &FontFaceSource::formatHint, Eq(RcString())),
      Field("techHints", &FontFaceSource::techHints, IsEmpty()));
}

template <typename TechHintsMatcher>
auto UrlFontSourceIs(std::string_view url, std::string_view formatHint,
                     TechHintsMatcher techHintsMatcher) {
  return AllOf(Field("kind", &FontFaceSource::kind, FontFaceSource::Kind::Url),
               Field("payload", &FontFaceSource::payload, VariantWith<RcString>(Eq(RcString(url)))),
               Field("formatHint", &FontFaceSource::formatHint, Eq(RcString(formatHint))),
               Field("techHints", &FontFaceSource::techHints, techHintsMatcher));
}

auto UrlFontSourceIs(std::string_view url) {
  return UrlFontSourceIs(url, "", IsEmpty());
}

template <typename BytesMatcher>
auto DataFontSourceIs(std::string_view formatHint, BytesMatcher bytesMatcher) {
  return AllOf(
      Field("kind", &FontFaceSource::kind, FontFaceSource::Kind::Data),
      Field("payload", &FontFaceSource::payload,
            VariantWith<std::shared_ptr<const std::vector<uint8_t>>>(Pointee(bytesMatcher))),
      Field("formatHint", &FontFaceSource::formatHint, Eq(RcString(formatHint))),
      Field("techHints", &FontFaceSource::techHints, IsEmpty()));
}

TEST(StylesheetParser, Empty) {
  ParseWarningSink disabled = ParseWarningSink::Disabled();
  EXPECT_THAT(StylesheetParser::Parse("", disabled).rules(), ElementsAre());
}

constexpr std::string_view kMediaUnknown =
    "CSS media query has an invalid or unsupported part, which never matches";
constexpr std::string_view kSupportsInvalid =
    "Invalid CSS @supports condition; this rule is ignored";

/// Supports only the `fill` property.
bool SupportsFill(const Declaration& declaration) {
  return declaration.name == "fill";
}

/// The selector text of each rule that applies in \p sheet, which was parsed from \p source.
std::vector<std::string> SelectorTexts(std::string_view source, const Stylesheet& sheet) {
  std::vector<std::string> result;
  for (const SelectorRule& rule : sheet.rules()) {
    result.push_back(SourceText(source, rule.selectorSourceRange));
  }
  return result;
}

TEST(StylesheetParser, MediaRulesApplyInSourceOrder) {
  constexpr std::string_view source = R"(
    a { fill: red; }
    @media screen { b { fill: red; } c { fill: red; } }
    @media print { d { fill: red; } }
    @MeDiA all { e { fill: red; } }
    @m\65 dia { f { fill: red; } }
    g { fill: red; }
  )";
  ParseWarningSink warnings;
  const Stylesheet sheet = StylesheetParser::Parse(source, warnings);
  EXPECT_THAT(SelectorTexts(source, sheet), ElementsAre("a", "b", "c", "e", "f", "g"));
  EXPECT_THAT(warnings.warnings(), IsEmpty());
}

TEST(StylesheetParser, NestedMediaRulesNeedEveryCondition) {
  constexpr std::string_view source = R"(
    @media screen { @media (min-width: 1px) { a { fill: red; } } b { fill: red; } }
    @media print { @media screen { c { fill: red; } } }
    @media screen { @media print { d { fill: red; } } }
  )";
  ParseWarningSink warnings;
  EXPECT_THAT(SelectorTexts(source, StylesheetParser::Parse(source, warnings)),
              ElementsAre("a", "b"));
  EXPECT_THAT(warnings.warnings(), IsEmpty());
}

TEST(StylesheetParser, UnknownMediaQueryWarnsAndDoesNotMatch) {
  constexpr std::string_view source =
      "  @media not (unknown) { a { fill: red; } } b { fill: red; }";
  ParseWarningSink warnings;
  EXPECT_THAT(SelectorTexts(source, StylesheetParser::Parse(source, warnings)), ElementsAre("b"));
  EXPECT_THAT(warnings.warnings(), ElementsAre(ParseDiagnostic::Warning(RcString(kMediaUnknown),
                                                                        FileOffset::Offset(2))));
}

TEST(StylesheetParser, SupportsRulesTestDeclarations) {
  constexpr std::string_view source = R"(
    @supports (fill: red) { a { fill: red; } @supports not (fill: red) { b { fill: red; } } }
    @SuPpOrTs (unknown: red) { c { fill: red; } }
    @supp\6f rts not (unknown: red) { @media print { d { fill: red; } } e { fill: red; } }
    f { fill: red; }
  )";
  ParseWarningSink warnings;
  EXPECT_THAT(SelectorTexts(source, StylesheetParser::Parse(
                                        source, warnings, {.supportsDeclaration = &SupportsFill})),
              ElementsAre("a", "e", "f"));
  EXPECT_THAT(warnings.warnings(), IsEmpty());
}

TEST(StylesheetParser, InvalidSupportsConditionDropsTheRule) {
  // An invalid rule does not end the section where imports are valid.
  constexpr std::string_view source =
      "@supports fill: red { a { fill: red; } } @import 'a.css'; b { fill: red; }";
  ParseWarningSink warnings;
  const Stylesheet sheet = StylesheetParser::Parse(source, warnings);
  EXPECT_THAT(SelectorTexts(source, sheet), ElementsAre("b"));
  EXPECT_THAT(sheet.imports(), testing::SizeIs(1));
  EXPECT_THAT(warnings.warnings(), ElementsAre(ParseDiagnostic::Warning(RcString(kSupportsInvalid),
                                                                        FileOffset::Offset(0))));
}

TEST(StylesheetParser, ConditionalRulesGovernFontFaces) {
  constexpr std::string_view source = R"(
    @supports (fill: red) { @font-face { font-family: A; src: url(a.woff); } }
    @media print { @font-face { font-family: B; src: url(b.woff); } }
    @font-face { font-family: C; src: url(c.woff); }
  )";
  ParseWarningSink warnings;
  Stylesheet sheet =
      StylesheetParser::Parse(source, warnings, {.supportsDeclaration = &SupportsFill});
  EXPECT_THAT(sheet.fontFaces(), ElementsAre(FontFaceIs("A", testing::SizeIs(1)),
                                             FontFaceIs("C", testing::SizeIs(1))));

  // An edit also reaches the font face that does not apply yet.
  sheet.editFontFaces([](FontFace& face) { face.familyName = RcString(face.familyName + "2"); });
  EXPECT_TRUE(StylesheetParser::ApplyMediaEnvironment(
      sheet, {.settings = {.mediaType = MediaType::Print}}));
  EXPECT_THAT(sheet.fontFaces(), ElementsAre(FontFaceIs("A2", testing::SizeIs(1)),
                                             FontFaceIs("B2", testing::SizeIs(1)),
                                             FontFaceIs("C2", testing::SizeIs(1))));
}

TEST(StylesheetParser, ApplyMediaEnvironmentSwitchesRules) {
  constexpr std::string_view source = R"(
    a { fill: red; }
    @media (max-width: 100px) { b { fill: red; } @media print { c { fill: red; } } }
    @media (min-width: 101px) { d { fill: red; } }
  )";
  const MediaEnvironment narrow{.viewportSize = Vector2d(100, 100)};
  ParseWarningSink warnings;
  Stylesheet sheet = StylesheetParser::Parse(source, warnings);
  EXPECT_THAT(SelectorTexts(source, sheet), ElementsAre("a", "d"));
  EXPECT_THAT(sheet.rulesInAnyMedia(), testing::SizeIs(4));

  EXPECT_TRUE(StylesheetParser::ApplyMediaEnvironment(sheet, narrow));
  EXPECT_THAT(SelectorTexts(source, sheet), ElementsAre("a", "b"));
  // No condition changes, so there is nothing to restyle.
  EXPECT_FALSE(StylesheetParser::ApplyMediaEnvironment(sheet, {.viewportSize = Vector2d(50, 100)}));

  EXPECT_TRUE(StylesheetParser::ApplyMediaEnvironment(
      sheet, {.settings = {.mediaType = MediaType::Print}, .viewportSize = Vector2d(50, 100)}));
  EXPECT_THAT(SelectorTexts(source, sheet), ElementsAre("a", "b", "c"));

  Stylesheet unconditional = StylesheetParser::Parse("a { fill: red; }", warnings);
  EXPECT_FALSE(StylesheetParser::ApplyMediaEnvironment(unconditional, narrow));
  EXPECT_THAT(unconditional.conditionalContent(), testing::IsNull());
}

TEST(StylesheetParser, MediaConditionsGovernLayerOrder) {
  // CSS Cascade 5: a layer declared where a condition is false does not join the layer order.
  constexpr std::string_view source = R"(
    @import "a.css" layer(imported) print;
    @media print { @layer one { a { fill: red; } } }
    @layer two, one;
  )";
  ParseWarningSink warnings;
  Stylesheet sheet = StylesheetParser::Parse(source, warnings);
  const auto events = [&] {
    std::vector<std::pair<LayerEvent::Kind, std::string>> result;
    for (const LayerEvent& event : sheet.layers()->events) {
      const LayerId layer = event.kind == LayerEvent::Kind::Import
                                ? sheet.imports()[event.index].layer
                                : static_cast<LayerId>(event.index);
      result.emplace_back(event.kind, std::string(sheet.layers()->nodes[layer].name));
    }
    return result;
  };
  using enum LayerEvent::Kind;
  EXPECT_THAT(events(),
              ElementsAre(testing::Pair(Statement, "two"), testing::Pair(Statement, "one")));

  ASSERT_TRUE(StylesheetParser::ApplyMediaEnvironment(
      sheet, {.settings = {.mediaType = MediaType::Print}}));
  EXPECT_THAT(events(),
              ElementsAre(testing::Pair(Import, "imported"), testing::Pair(Block, "one"),
                          testing::Pair(Statement, "two"), testing::Pair(Statement, "one")));
}

TEST(StylesheetParser, ConditionalRulesShareTheRuleLimit) {
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  std::string source;
  for (std::size_t i = 0; i < RuleParser::kMaximumRules; ++i) {
    source += "@media print{}";
  }
  EXPECT_FALSE(StylesheetParser::Parse(source, warnings).securityStats().rejected);

  std::string nested = "@media print{";
  for (std::size_t i = 0; i < RuleParser::kMaximumRules; ++i) {
    nested += "@media print{}";
  }
  nested += "}";
  EXPECT_TRUE(StylesheetParser::Parse(nested, warnings).securityStats().rejected);
}

TEST(StylesheetParser, DeeplyNestedConditionsAreBounded) {
  constexpr std::size_t kDepth = 20'000;
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  std::string rules;
  for (std::size_t i = 0; i < kDepth; ++i) {
    rules += "@media screen{";
  }
  rules += "a{fill:red}";
  EXPECT_THAT(StylesheetParser::Parse(rules, warnings).rules(), IsEmpty());

  const std::string condition =
      "@media " + std::string(kDepth, '(') + std::string(kDepth, ')') + "{a{fill:red}}";
  EXPECT_THAT(StylesheetParser::Parse(condition, warnings).rules(), IsEmpty());
}

auto ImportIs(std::string_view url, std::size_t offset) {
  return AllOf(Field("url", &ImportRule::url, Eq(RcString(url))),
               Field("sourceOffset", &ImportRule::sourceOffset, Eq(FileOffset::Offset(offset))));
}

auto WarningReasonsAre(std::vector<std::string> reasons) {
  std::vector<testing::Matcher<ParseDiagnostic>> matchers;
  for (std::string& reason : reasons) {
    matchers.push_back(Field("reason", &ParseDiagnostic::reason, Eq(RcString(reason))));
  }
  return ElementsAreArray(matchers);
}

constexpr std::string_view kImportNotFirst =
    "CSS @import must precede all other rules; this import is ignored";
constexpr std::string_view kImportInvalid =
    "CSS @import requires a single non-empty URL or string; this import is ignored";
constexpr std::string_view kImportSupportsInvalid =
    "Invalid CSS @import supports() condition; this import is ignored";

TEST(StylesheetParser, ImportFormsAreRetainedBeforeFollowingRules) {
  const std::array<std::string_view, 6> imports = {
      R"(@import "theme.css";)",           R"(@import url("theme.css");)",
      R"(@ImPoRt url(theme.css);)",        R"(@\69mport "theme.css";)",
      R"(@\000069 mport url(theme.css);)", R"(@import url( 'theme.css' ) ;)"};
  for (const std::string_view import : imports) {
    SCOPED_TRACE(import);
    const std::string source = "  " + std::string(import) + " rect { fill: green; }";
    ParseWarningSink warnings;
    const Stylesheet sheet = StylesheetParser::Parse(source, warnings);
    EXPECT_THAT(sheet.rules(), testing::SizeIs(1));
    EXPECT_THAT(sheet.fontFaces(), IsEmpty());
    EXPECT_THAT(sheet.imports(), ElementsAre(ImportIs("theme.css", 2)));
    EXPECT_THAT(warnings.warnings(), IsEmpty());
  }
}

TEST(StylesheetParser, ImportAtEofWithoutSemicolonIsRetained) {
  ParseWarningSink warnings;
  const Stylesheet sheet = StylesheetParser::Parse("\n  @import \"../green.css\"\n", warnings);
  EXPECT_THAT(sheet.rules(), IsEmpty());
  EXPECT_THAT(sheet.imports(), ElementsAre(ImportIs("../green.css", 3)));
  EXPECT_THAT(warnings.warnings(), IsEmpty());
}

TEST(StylesheetParser, ImportOffsetIncludesRemovedCharsetPrefix) {
  constexpr std::string_view source =
      "@charset \"UTF-8\";  @import 'theme.css'; rect { fill: green; }";
  ParseWarningSink warnings;
  const Stylesheet sheet = StylesheetParser::Parse(source, warnings);
  EXPECT_THAT(sheet.rules(), testing::SizeIs(1));
  EXPECT_THAT(sheet.imports(), ElementsAre(ImportIs("theme.css", source.find("@import"))));
}

TEST(StylesheetParser, MultipleImportsKeepSourceOrder) {
  ParseWarningSink warnings;
  const Stylesheet sheet =
      StylesheetParser::Parse("@import 'a.css'; @import url(b.css); @import \"c.css\";", warnings);
  EXPECT_THAT(sheet.imports(),
              ElementsAre(ImportIs("a.css", 0), ImportIs("b.css", 17), ImportIs("c.css", 37)));
  EXPECT_THAT(warnings.warnings(), IsEmpty());
}

TEST(StylesheetParser, ImportAfterAnotherRuleIsIgnored) {
  const std::array<std::string_view, 4> leadingRules = {
      "rect { fill: green; }",
      "@font-face { font-family: Local; src: local(Local); }",
      "@media all { rect { fill: red; } }",
      "@layer base { rect { fill: red; } }",
  };
  for (const std::string_view leading : leadingRules) {
    SCOPED_TRACE(leading);
    const std::string source = std::string(leading) + " @import 'late.css';";
    ParseWarningSink warnings;
    const Stylesheet sheet = StylesheetParser::Parse(source, warnings);
    EXPECT_THAT(sheet.imports(), IsEmpty());
    ASSERT_FALSE(warnings.warnings().empty());
    EXPECT_EQ(warnings.warnings().back().reason, RcString(kImportNotFirst));
    EXPECT_THAT(warnings.warnings().back().range.start, Eq(FileOffset::Offset(leading.size() + 1)));
  }
}

TEST(StylesheetParser, ImportMayFollowLayerStatementsUnknownAndInvalidRules) {
  // CSS Cascade 5: @import must precede all *valid* rules other than @charset and @layer
  // statements. Unknown at-rules, block at-rules without a block, and style rules that fail to
  // parse are dropped and do not count.
  constexpr std::string_view source =
      "@layer base, theme; @unknown-rule foo; @media screen; a,,b { fill: red; } "
      "@import 'a.css';";
  ParseWarningSink warnings;
  const Stylesheet sheet = StylesheetParser::Parse(source, warnings);
  EXPECT_THAT(sheet.rules(), IsEmpty());
  EXPECT_THAT(sheet.imports(), ElementsAre(ImportIs("a.css", source.find("@import"))));
}

TEST(StylesheetParser, ImportMediaAllIsUnconditional) {
  for (const std::string_view source :
       {"@import 'a.css' all;", "@import url(a.css) ALL ;", "@import 'a.css'   all"}) {
    SCOPED_TRACE(source);
    ParseWarningSink warnings;
    const Stylesheet sheet = StylesheetParser::Parse(source, warnings);
    EXPECT_THAT(sheet.imports(), ElementsAre(ImportIs("a.css", 0)));
    EXPECT_THAT(warnings.warnings(), IsEmpty());
  }
}

TEST(StylesheetParser, ImportConditions) {
  struct Case {
    std::string_view import;  ///< A string literal.
    bool applies;
    std::vector<std::string> warnings;
  };
  const std::string unknown(kMediaUnknown);
  const std::string invalidSupports(kImportSupportsInvalid);
  for (const Case& testCase : std::initializer_list<Case>{
           {"@import 'a.css' screen;", true, {}},
           {"@import 'a.css' print, all;", true, {}},
           {"@import 'a.css' print;", false, {}},
           {"@import 'a.css' (min-width: 10px);", true, {}},
           {"@import 'a.css' (max-width: 10px);", false, {}},
           {"@import 'a.css' supports(fill: red);", true, {}},
           {"@import 'a.css' supports(not (fill: red)) screen;", false, {}},
           {"@import 'a.css' LAYER(base) supports((fill: red)) screen;", true, {}},
           {"@import 'a.css' supports(fill: red) print;", false, {}},
           {"@import 'a.css' supports(!);", false, {invalidSupports}},
           {"@import 'a.css' (unknown);", false, {unknown}},
           // An invalid layer() is an unknown part of the media query.
           {"@import 'a.css' layer();", false, {unknown}},
           {"@import 'a.css' layer(base . theme);", false, {unknown}},
       }) {
    SCOPED_TRACE(testCase.import);
    const std::string css =
        std::string(testCase.import) + " @import 'b.css'; rect { fill: green; }";
    ParseWarningSink warnings;
    const Stylesheet sheet =
        StylesheetParser::Parse(css, warnings, {.supportsDeclaration = &SupportsFill});
    // An import that does not apply is still an import: a later one stays valid.
    const auto last = ImportIs("b.css", testCase.import.size() + 1);
    if (testCase.applies) {
      EXPECT_THAT(sheet.imports(), ElementsAre(ImportIs("a.css", 0), last));
    } else {
      EXPECT_THAT(sheet.imports(), ElementsAre(last));
    }
    EXPECT_THAT(sheet.rules(), testing::SizeIs(1));
    EXPECT_THAT(warnings.warnings(), WarningReasonsAre(testCase.warnings));
  }
}

TEST(StylesheetParser, LayerEventsKeepImportAndDeclarationOrder) {
  constexpr std::string_view source = R"css(
    @import "plain.css";
    @import "missing.css" layer(reset);
    @import "anonymous.css" layer All;
    @import "another.css" layer;
    @layer reset, theme;
    @import "too-late.css";
    @layer theme {
      rect { fill: red; }
      @layer core { circle { fill: blue; } }
      @layer core { path { fill: green; } }
    }
    line { fill: none; }
  )css";
  ParseWarningSink warnings;
  const Stylesheet sheet = StylesheetParser::Parse(source, warnings);
  ASSERT_THAT(sheet.layers(), testing::NotNull());
  const auto& layers = *sheet.layers();
  EXPECT_THAT(layers.nodes, ElementsAre(Field("name", &LayerNode::name, Eq("reset")),
                                        Field("name", &LayerNode::name, Eq("")),
                                        Field("name", &LayerNode::name, Eq("")),
                                        Field("name", &LayerNode::name, Eq("theme")),
                                        Field("name", &LayerNode::name, Eq("core"))));
  ASSERT_THAT(layers.nodes, testing::SizeIs(5));
  EXPECT_EQ(layers.nodes[4].parent, 3);
  EXPECT_THAT(sheet.imports(), ElementsAre(Field("layer", &ImportRule::layer, Eq(kUnlayered)),
                                           Field("layer", &ImportRule::layer, Eq(0)),
                                           Field("layer", &ImportRule::layer, Eq(1)),
                                           Field("layer", &ImportRule::layer, Eq(2))));
  using Kind = LayerEvent::Kind;
  const auto eventIs = [](Kind kind, std::uint32_t index) {
    return testing::AllOf(Field("kind", &LayerEvent::kind, Eq(kind)),
                          Field("index", &LayerEvent::index, Eq(index)));
  };
  EXPECT_THAT(layers.events, ElementsAre(eventIs(Kind::Import, 0), eventIs(Kind::Import, 1),
                                         eventIs(Kind::Import, 2), eventIs(Kind::Import, 3),
                                         eventIs(Kind::Statement, 0), eventIs(Kind::Statement, 3),
                                         eventIs(Kind::Block, 3), eventIs(Kind::Block, 4),
                                         eventIs(Kind::Block, 4)));
  EXPECT_THAT(sheet.rules(), ElementsAre(Field("layer", &SelectorRule::layer, Eq(3)),
                                         Field("layer", &SelectorRule::layer, Eq(4)),
                                         Field("layer", &SelectorRule::layer, Eq(4)),
                                         Field("layer", &SelectorRule::layer, Eq(kUnlayered))));
  ASSERT_THAT(sheet.rules(), testing::SizeIs(4));
  EXPECT_EQ(sheet.rules()[1].selectorSourceRange.start, FileOffset::Offset(source.find("circle")));
  EXPECT_THAT(warnings.warnings(), WarningReasonsAre({std::string(kImportNotFirst)}));
}

TEST(StylesheetParser, LayerSegmentsUseDecodedCaseSensitiveIdentity) {
  ParseWarningSink warnings;
  const Stylesheet sheet = StylesheetParser::Parse(
      R"css(@layer a\.b, a.b, A, a.b; @layer { rect { fill: red; } } @layer {})css", warnings);
  ASSERT_THAT(sheet.layers(), testing::NotNull());
  EXPECT_THAT(sheet.layers()->nodes, ElementsAre(Field("name", &LayerNode::name, Eq("a.b")),
                                                 Field("name", &LayerNode::name, Eq("a")),
                                                 Field("name", &LayerNode::name, Eq("b")),
                                                 Field("name", &LayerNode::name, Eq("A")),
                                                 Field("name", &LayerNode::name, Eq("")),
                                                 Field("name", &LayerNode::name, Eq(""))));
  ASSERT_THAT(sheet.layers()->nodes, testing::SizeIs(6));
  EXPECT_EQ(sheet.layers()->nodes[0].parent, kUnlayered);
  EXPECT_EQ(sheet.layers()->nodes[2].parent, 1);
  EXPECT_THAT(sheet.rules(), ElementsAre(Field("layer", &SelectorRule::layer, Eq(4))));
  EXPECT_THAT(warnings.warnings(), IsEmpty());
}

TEST(StylesheetParser, RejectedLayerStatementsLeaveNoPartialMetadata) {
  std::string source = "@layer valid, InHeRiT; @layer x,y { rect { fill: red; } } @layer ";
  for (std::size_t i = 0; i <= Stylesheet::kMaximumLayerDepth; ++i) {
    source += i == 0 ? "over" : ".over";
  }
  source += "; @layer kept; rect { fill: green; }";
  ParseWarningSink warnings;
  const Stylesheet sheet = StylesheetParser::Parse(source, warnings);
  ASSERT_THAT(sheet.layers(), testing::NotNull());
  EXPECT_THAT(sheet.layers()->nodes, ElementsAre(Field("name", &LayerNode::name, Eq("kept"))));
  EXPECT_THAT(sheet.rules(), ElementsAre(Field("layer", &SelectorRule::layer, Eq(kUnlayered))));
  EXPECT_THAT(warnings.warnings(), testing::SizeIs(3));
}

TEST(StylesheetParser, LayerNamesMustBeValidIdentifierSegments) {
  for (const std::string_view name : {"42", "outer.42", "-", "outer..inner"}) {
    SCOPED_TRACE(name);
    ParseWarningSink warnings;
    const Stylesheet sheet = StylesheetParser::Parse(
        "@layer " + std::string(name) + " { rect { fill: red; } }", warnings);
    EXPECT_THAT(sheet.rules(), IsEmpty());
    EXPECT_THAT(sheet.layers(), testing::IsNull());
    EXPECT_THAT(warnings.warnings(), WarningReasonsAre({"Invalid CSS cascade layer name"}));
  }
  ParseWarningSink warnings;
  const Stylesheet sheet =
      StylesheetParser::Parse("@layer palette.spring-green { rect { fill: green; } }", warnings);
  EXPECT_THAT(sheet.rules(), testing::SizeIs(1));
  EXPECT_THAT(sheet.layers(), testing::NotNull());
  EXPECT_THAT(warnings.warnings(), IsEmpty());
}

TEST(StylesheetParser, LayerNameLimitRollsBackAnIncompleteStatement) {
  std::string source = "@layer ";
  for (std::size_t i = 1; i < Stylesheet::kMaximumLayers; ++i) {
    if (i != 1) {
      source += ',';
    }
    source += "layer" + std::to_string(i);
  }
  source += "; @layer discarded1, discarded2; @layer kept { rect { fill: green; } }";
  ParseWarningSink warnings;
  const Stylesheet sheet = StylesheetParser::Parse(source, warnings);
  ASSERT_THAT(sheet.layers(), testing::NotNull());
  EXPECT_THAT(sheet.layers()->nodes, testing::SizeIs(Stylesheet::kMaximumLayers));
  EXPECT_EQ(sheet.layers()->nodes.back().name, "kept");
  EXPECT_THAT(sheet.rules(), ElementsAre(Field("layer", &SelectorRule::layer,
                                               Eq(Stylesheet::kMaximumLayers - 1))));
  EXPECT_THAT(warnings.warnings(),
              WarningReasonsAre({"CSS cascade layer limit exceeded; this rule is ignored"}));
}

TEST(StylesheetParser, LayerBodiesShareTheStylesheetRuleAdmissionLimit) {
  std::string source = "@layer a {";
  for (std::size_t i = 0; i < RuleParser::kMaximumRules; ++i) {
    source += "x{}";
  }
  source += "}";
  ParseWarningSink warnings;
  const Stylesheet sheet = StylesheetParser::Parse(source, warnings);
  EXPECT_THAT(sheet.rules(), testing::SizeIs(RuleParser::kMaximumRules - 1));
  EXPECT_THAT(sheet.securityStats().rejected, testing::IsTrue());
}

TEST(StylesheetParser, MalformedImportsAreDiagnosedAndIgnored) {
  for (const std::string_view source :
       {"@import;", "@import ;", "@import 12;", "@import theme;", "@import '';", "@import url();",
        "@import 'a.css' {}", "@import 'a.css' 'b.css';", "@import attr(x);"}) {
    SCOPED_TRACE(source);
    ParseWarningSink warnings;
    const Stylesheet sheet = StylesheetParser::Parse(source, warnings);
    EXPECT_THAT(sheet.imports(), IsEmpty());
    EXPECT_THAT(warnings.warnings(), ElementsAre(ParseDiagnostic::Warning(RcString(kImportInvalid),
                                                                          FileOffset::Offset(0))));
  }
}

TEST(StylesheetParser, ImportWarningsDoNotEchoTargets) {
  ParseWarningSink warnings;
  std::ignore = StylesheetParser::Parse(
      "rect {} @import 'https://example.test/private-target.css'; "
      "@import 'https://example.test/private-target.css' screen;",
      warnings);
  EXPECT_THAT(warnings.warnings(),
              WarningReasonsAre({std::string(kImportNotFirst), std::string(kImportNotFirst)}));
  for (const ParseDiagnostic& warning : warnings.warnings()) {
    EXPECT_THAT(std::string_view(warning.reason), testing::Not(testing::HasSubstr("example.test")));
  }
}

TEST(StylesheetParser, IgnoredImportWarningsAreCappedWithoutDroppingLocalRules) {
  std::string source = "rect { fill: green; }";
  for (std::size_t i = 0; i <= ParseWarningSink::kMaximumWarnings; ++i) {
    source += "@import 'https://example.test/private-target.css';";
  }
  ParseWarningSink warnings;
  const Stylesheet sheet = StylesheetParser::Parse(source, warnings);
  EXPECT_THAT(sheet.rules(), testing::SizeIs(1));
  EXPECT_THAT(sheet.imports(), IsEmpty());
  EXPECT_THAT(sheet.securityStats().rejected, testing::IsFalse());
  EXPECT_THAT(warnings.warnings(), testing::SizeIs(ParseWarningSink::kMaximumWarnings));
  EXPECT_THAT(warnings.resourceLimitExceeded(), testing::IsTrue());
  EXPECT_LE(warnings.warningBytes(), ParseWarningSink::kMaximumWarningBytes);
}

TEST(StylesheetParser, ImportsConsumeTheRuleAdmissionBudget) {
  std::string source;
  for (std::size_t i = 0; i <= RuleParser::kMaximumRules; ++i) {
    source += "@import 'a.css';";
  }
  ParseWarningSink warnings;
  const Stylesheet sheet = StylesheetParser::Parse(source, warnings);
  EXPECT_THAT(sheet.securityStats().rejected, testing::IsTrue());
}

TEST(StylesheetParser, WithRules) {
  ParseWarningSink disabled = ParseWarningSink::Disabled();
  EXPECT_THAT(StylesheetParser::Parse(R"(
    test, .class {
      name: value;
    }
  )",
                                      disabled)
                  .rules(),
              ElementsAre(SelectorRuleIs(
                  SelectorsAre(ComplexSelectorIs(EntryIs(TypeSelectorIs("test"))),
                               ComplexSelectorIs(EntryIs(ClassSelectorIs("class")))),
                  ElementsAre(DeclarationIs("name", ElementsAre(TokenIsIdent("value")))))));
}

TEST(StylesheetParser, SelectorRuleSourceRanges) {
  constexpr std::string_view kCss =
      "  rect.cls, [data-tone=\"warm\"] { fill: url(#paint); stroke: blue; }\n";
  ParseWarningSink disabled = ParseWarningSink::Disabled();
  const Stylesheet sheet = StylesheetParser::Parse(kCss, disabled);
  EXPECT_THAT(
      sheet.rules(),
      ElementsAre(AllOf(
          Field("ruleSourceRange", &SelectorRule::ruleSourceRange,
                SourceRangeTextIs(
                    kCss, R"(rect.cls, [data-tone="warm"] { fill: url(#paint); stroke: blue; })")),
          Field("selectorSourceRange", &SelectorRule::selectorSourceRange,
                SourceRangeTextIs(kCss, R"(rect.cls, [data-tone="warm"])")),
          Field("selectorEntrySourceRanges", &SelectorRule::selectorEntrySourceRanges,
                ElementsAre(SourceRangeTextIs(kCss, "rect.cls"),
                            SourceRangeTextIs(kCss, R"([data-tone="warm"])"))))));
}

// An escaped vertical tab is part of an identifier (vertical tab is not CSS whitespace), so the
// selector range keeps it.
TEST(StylesheetParser, SelectorRangesKeepEscapedVerticalTab) {
  constexpr std::string_view kCss = "a\\\v{fill:red}";
  ParseWarningSink disabled = ParseWarningSink::Disabled();
  const Stylesheet sheet = StylesheetParser::Parse(kCss, disabled);
  EXPECT_THAT(
      sheet.rules(),
      ElementsAre(AllOf(Field("selectorSourceRange", &SelectorRule::selectorSourceRange,
                              SourceRangeTextIs(kCss, "a\\\v")),
                        Field("selectorEntrySourceRanges", &SelectorRule::selectorEntrySourceRanges,
                              ElementsAre(SourceRangeTextIs(kCss, "a\\\v"))))));
}

TEST(StylesheetParser, SelectorRangesIgnoreCommasAndBracesInStrings) {
  constexpr std::string_view kCss =
      R"(rect[data-list="a,b"], circle { background: url("}"); /* } */ fill: red; })";
  ParseWarningSink disabled = ParseWarningSink::Disabled();
  const Stylesheet sheet = StylesheetParser::Parse(kCss, disabled);
  EXPECT_THAT(
      sheet.rules(),
      ElementsAre(AllOf(
          Field("ruleSourceRange", &SelectorRule::ruleSourceRange, SourceRangeTextIs(kCss, kCss)),
          Field("selectorEntrySourceRanges", &SelectorRule::selectorEntrySourceRanges,
                ElementsAre(SourceRangeTextIs(kCss, R"(rect[data-list="a,b"])"),
                            SourceRangeTextIs(kCss, "circle"))))));
}

TEST(StylesheetParser, SelectorRangesHandleCommentsEscapesAndNestedArguments) {
  constexpr std::string_view kCss =
      R"(  rect/*,*/, :is(.a, [data-x="a\",b"]), path:nth-child(2n + 1) { fill: red; })";
  ParseWarningSink disabled = ParseWarningSink::Disabled();
  const Stylesheet sheet = StylesheetParser::Parse(kCss, disabled);
  EXPECT_THAT(
      sheet.rules(),
      ElementsAre(Field("selectorEntrySourceRanges", &SelectorRule::selectorEntrySourceRanges,
                        ElementsAre(SourceRangeTextIs(kCss, "rect/*,*/"),
                                    SourceRangeTextIs(kCss, R"(:is(.a, [data-x="a\",b"]))"),
                                    SourceRangeTextIs(kCss, "path:nth-child(2n + 1)")))));
}

TEST(StylesheetParser, SelectorRuleSourceRangeUsesStylesheetEndForUnclosedRule) {
  constexpr std::string_view kCss = R"(rect { fill: "}"; /* unfinished)";
  ParseWarningSink disabled = ParseWarningSink::Disabled();

  const Stylesheet sheet = StylesheetParser::Parse(kCss, disabled);

  EXPECT_THAT(sheet.rules(),
              ElementsAre(AllOf(Field("ruleSourceRange", &SelectorRule::ruleSourceRange,
                                      SourceRangeTextIs(kCss, kCss)),
                                Field("selectorSourceRange", &SelectorRule::selectorSourceRange,
                                      SourceRangeTextIs(kCss, "rect")))));
}

TEST(StylesheetParser, InvalidSelectorWarnsAndSkipsRule) {
  ParseWarningSink warningSink;
  const Stylesheet sheet =
      StylesheetParser::Parse(R"(, { color: red; } rect { fill: blue; })", warningSink);

  EXPECT_THAT(sheet.rules(), ElementsAre(_));
  EXPECT_THAT(
      warningSink.warnings(),
      testing::Contains(testing::Field(&ParseDiagnostic::reason,
                                       testing::HasSubstr("Unexpected token when parsing compound "
                                                          "selector"))));
}

TEST(StylesheetParser, FontFace) {
  ParseWarningSink disabled = ParseWarningSink::Disabled();
  Stylesheet sheet = StylesheetParser::Parse(R"(
    @font-face {
      font-family: test;
      src: url(test.woff);
    }
    svg { fill: red; }
  )",
                                             disabled);

  EXPECT_THAT(sheet.fontFaces(),
              ElementsAre(FontFaceIs("test", ElementsAre(UrlFontSourceIs("test.woff")))));
}

TEST(StylesheetParser, FontFaceMultiWordAndQuotedFamilyNames) {
  ParseWarningSink disabled = ParseWarningSink::Disabled();
  const Stylesheet sheet = StylesheetParser::Parse(R"(
    @font-face {
      font-family: Noto Sans;
      src: url(noto-sans.woff);
    }
    @font-face {
      font-family:   My   Custom	Font  ;
      src: url(custom.woff);
    }
    @font-face {
      font-family: "Quoted  Family  Name";
      src: url(quoted.woff);
    }
    @font-face {
      font-family: My Serif;
      src: url(my-serif.woff);
    }
    @font-face {
      font-family: Noto/*comment*/Sans;
      src: url(comment.woff);
    }
    @font-face {
      font-family: "serif";
      src: url(quoted-serif.woff);
    }
    @font-face {
      font-family: Valid Name;
      font-family: Invalid, List;
      font-family: "";
      font-family: Ignored Important !important;
      src: url(fallback.woff);
    }
  )",
                                                   disabled);

  EXPECT_THAT(
      sheet.fontFaces(),
      ElementsAre(FontFaceIs("Noto Sans", ElementsAre(UrlFontSourceIs("noto-sans.woff"))),
                  FontFaceIs("My Custom Font", ElementsAre(UrlFontSourceIs("custom.woff"))),
                  FontFaceIs("Quoted  Family  Name", ElementsAre(UrlFontSourceIs("quoted.woff"))),
                  FontFaceIs("My Serif", ElementsAre(UrlFontSourceIs("my-serif.woff"))),
                  FontFaceIs("Noto Sans", ElementsAre(UrlFontSourceIs("comment.woff"))),
                  FontFaceIs("serif", ElementsAre(UrlFontSourceIs("quoted-serif.woff"))),
                  FontFaceIs("Valid Name", ElementsAre(UrlFontSourceIs("fallback.woff")))));
}

TEST(StylesheetParser, FontFaceInvalidFamilyNamesRejected) {
  ParseWarningSink disabled = ParseWarningSink::Disabled();
  const Stylesheet sheet = StylesheetParser::Parse(R"(
    @font-face { font-family: Noto Sans, serif; src: url(a.woff); }
    @font-face { font-family: "Noto" Sans; src: url(b.woff); }
    @font-face { font-family: "Noto", "Sans"; src: url(c.woff); }
    @font-face { font-family: Noto 2; src: url(d.woff); }
    @font-face { font-family: 123; src: url(e.woff); }
    @font-face { font-family: inherit; src: url(f.woff); }
    @font-face { font-family: initial; src: url(g.woff); }
    @font-face { font-family: unset; src: url(h.woff); }
    @font-face { font-family: revert; src: url(i.woff); }
    @font-face { font-family: revert-layer; src: url(j.woff); }
    @font-face { font-family: default; src: url(k.woff); }
    @font-face { font-family: Noto inherit; src: url(l.woff); }
    @font-face { font-family: serif; src: url(m.woff); }
    @font-face { font-family: sans-serif; src: url(n.woff); }
    @font-face { font-family: emoji; src: url(q.woff); }
    @font-face { font-family: Noto Sans !important; src: url(o.woff); }
    @font-face { font-family: ""; src: url(p.woff); }
  )",
                                                   disabled);

  EXPECT_THAT(sheet.fontFaces(), testing::IsEmpty());
}

TEST(StylesheetParser, FontFaceMatchingDescriptors) {
  ParseWarningSink disabled = ParseWarningSink::Disabled();
  const Stylesheet sheet = StylesheetParser::Parse(R"(
    @font-face {
      font-family: Test; src: url(bold.woff);
      font-weight: bold; font-style: italic; font-stretch: condensed;
    }
    @font-face {
      font-family: Test; src: url(regular.woff);
      font-weight: normal; font-style: normal; font-stretch: normal;
    }
  )",
                                                   disabled);
  ASSERT_THAT(sheet.fontFaces(), testing::SizeIs(2));
  EXPECT_EQ(sheet.fontFaces()[0].fontWeight, 700);
  EXPECT_EQ(sheet.fontFaces()[0].fontStyle, 1);
  EXPECT_EQ(sheet.fontFaces()[0].fontStretch, 3);
  EXPECT_EQ(sheet.fontFaces()[1].fontWeight, 400);
  EXPECT_EQ(sheet.fontFaces()[1].fontStyle, 0);
  EXPECT_EQ(sheet.fontFaces()[1].fontStretch, 5);
  EXPECT_NE(FontFaceIdentityKey(sheet.fontFaces()[0]), FontFaceIdentityKey(sheet.fontFaces()[1]));
}

TEST(StylesheetParser, FontFaceIntegerWeights) {
  for (const int weight : {1, 100, 400, 550, 900, 1000}) {
    SCOPED_TRACE(weight);
    ParseWarningSink disabled = ParseWarningSink::Disabled();
    const Stylesheet sheet = StylesheetParser::Parse(
        "@font-face { font-family: Test; src: url(font.woff); font-weight: " +
            std::to_string(weight) + "; }",
        disabled);
    ASSERT_THAT(sheet.fontFaces(), testing::SizeIs(1));
    EXPECT_EQ(sheet.fontFaces()[0].fontWeight, weight);
  }
}

TEST(StylesheetParser, FontFaceWeightRangesNormalizeInclusiveEndpoints) {
  struct Case {
    std::string_view declaration;
    int minimum;
    int maximum;
  };
  const std::array<Case, 7> ranges = {{{"100 900", 100, 900},
                                       {"900 100", 100, 900},
                                       {"1 1000", 1, 1000},
                                       {"normal bold", 400, 700},
                                       {"bold normal", 400, 700},
                                       {"100\t \t900", 100, 900},
                                       {"900/**/100", 100, 900}}};
  for (const auto& range : ranges) {
    SCOPED_TRACE(range.declaration);
    ParseWarningSink disabled = ParseWarningSink::Disabled();
    const Stylesheet sheet = StylesheetParser::Parse(
        "@font-face { font-family: Test; src: url(font.woff); font-weight: " +
            std::string(range.declaration) + "; }",
        disabled);
    ASSERT_THAT(sheet.fontFaces(), testing::SizeIs(1));
    EXPECT_THAT(sheet.fontFaces().front().fontWeight, testing::Eq(range.minimum));
    EXPECT_THAT(sheet.fontFaces().front().fontWeightMaximum, testing::Optional(range.maximum));
    EXPECT_THAT(sheet.fontFaces().front().normalizedFontWeightRange(),
                testing::Pair(range.minimum, range.maximum));
  }
}

TEST(StylesheetParser, FontFaceRangeIdentityIncludesBothEndpoints) {
  ParseWarningSink disabled = ParseWarningSink::Disabled();
  const Stylesheet sheet = StylesheetParser::Parse(R"(
    @font-face { font-family: Test; src: url(font.woff); font-weight: 100 600; }
    @font-face { font-family: Test; src: url(font.woff); font-weight: 100 900; }
    @font-face { font-family: Test; src: url(font.woff); font-weight: 400; }
    @font-face { font-family: Test; src: url(font.woff); font-weight: 400 400; }
  )",
                                                   disabled);
  ASSERT_THAT(sheet.fontFaces(), testing::SizeIs(4));
  EXPECT_THAT(FontFaceIdentityKey(sheet.fontFaces()[0]),
              testing::Ne(FontFaceIdentityKey(sheet.fontFaces()[1])));
  EXPECT_THAT(FontFaceIdentityKey(sheet.fontFaces()[2]),
              testing::Eq(FontFaceIdentityKey(sheet.fontFaces()[3])));
}

TEST(StylesheetParser, FontFaceRecordsWhichRangesAreDeclared) {
  ParseWarningSink disabled = ParseWarningSink::Disabled();
  const Stylesheet sheet = StylesheetParser::Parse(R"(
    @font-face { font-family: Test; src: url(font.woff); }
    @font-face { font-family: Test; src: url(font.woff); font-weight: 400; }
    @font-face { font-family: Test; src: url(font.woff); font-stretch: normal; }
    @font-face { font-family: Test; src: url(font.woff); font-weight: auto; font-stretch: none; }
  )",
                                                   disabled);
  ASSERT_THAT(sheet.fontFaces(), testing::SizeIs(4));
  const auto declares = [](bool weight, bool stretch) {
    return testing::AllOf(testing::Field(&FontFace::fontWeightDeclared, weight),
                          testing::Field(&FontFace::fontStretchDeclared, stretch));
  };
  EXPECT_THAT(sheet.fontFaces(),
              testing::ElementsAre(declares(false, false), declares(true, false),
                                   declares(false, true), declares(false, false)));
  EXPECT_THAT(FontFaceIdentityKey(sheet.fontFaces()[0]),
              testing::Ne(FontFaceIdentityKey(sheet.fontFaces()[1])));
  EXPECT_THAT(FontFaceIdentityKey(sheet.fontFaces()[0]),
              testing::Eq(FontFaceIdentityKey(sheet.fontFaces()[3])));
}

TEST(StylesheetParser, FontFaceWeightRangeUpdatesAreAtomic) {
  for (const std::string_view invalid :
       {"0 800", "100 1001", "100.5 700", "100 700 garbage", "100 700 900", "100,700",
        "normal inherit", "100 900!important"}) {
    SCOPED_TRACE(invalid);
    ParseWarningSink disabled = ParseWarningSink::Disabled();
    const Stylesheet sheet = StylesheetParser::Parse(
        "@font-face { font-family: Test; src: url(font.woff); font-weight:200 600; font-weight:" +
            std::string(invalid) + "; }",
        disabled);
    ASSERT_THAT(sheet.fontFaces(), testing::SizeIs(1));
    EXPECT_THAT(sheet.fontFaces().front().normalizedFontWeightRange(), testing::Pair(200, 600));
  }
  ParseWarningSink disabled = ParseWarningSink::Disabled();
  const Stylesheet scalar = StylesheetParser::Parse(R"(
    @font-face { font-family: Test; src: url(font.woff); font-weight:200 600; font-weight:bold; }
  )",
                                                    disabled);
  ASSERT_THAT(scalar.fontFaces(), testing::SizeIs(1));
  EXPECT_THAT(scalar.fontFaces().front().fontWeightMaximum, testing::Eq(std::nullopt));
  EXPECT_THAT(scalar.fontFaces().front().normalizedFontWeightRange(), testing::Pair(700, 700));
}

TEST(StylesheetParser, FontFaceWidthRangeIdentityUsesBothPercentageEndpoints) {
  ParseWarningSink disabled = ParseWarningSink::Disabled();
  const Stylesheet sheet = StylesheetParser::Parse(R"(
    @font-face { font-family: Test; src: url(font.woff); font-stretch: 50% 87.5%; }
    @font-face { font-family: Test; src: url(font.woff); font-stretch: 50% 90%; }
    @font-face { font-family: Test; src: url(font.woff); font-stretch: 87.5% 50%; }
  )",
                                                   disabled);
  ASSERT_THAT(sheet.fontFaces(), testing::SizeIs(3));
  EXPECT_THAT(FontFaceIdentityKey(sheet.fontFaces()[0]),
              testing::Ne(FontFaceIdentityKey(sheet.fontFaces()[1])));
  EXPECT_THAT(FontFaceIdentityKey(sheet.fontFaces()[0]),
              testing::Eq(FontFaceIdentityKey(sheet.fontFaces()[2])));
}

TEST(StylesheetParser, FontFaceWidthPercentageAndKeywordShareIdentity) {
  ParseWarningSink disabled = ParseWarningSink::Disabled();
  const Stylesheet sheet = StylesheetParser::Parse(R"(
    @font-face { font-family: Test; src: url(font.woff); font-stretch: condensed; }
    @font-face { font-family: Test; src: url(font.woff); font-stretch: 75%; }
    @font-face { font-family: Test; src: url(font.woff); font-stretch: 75% 75%; }
  )",
                                                   disabled);
  ASSERT_THAT(sheet.fontFaces(), testing::SizeIs(3));
  EXPECT_THAT(FontFaceIdentityKey(sheet.fontFaces()[0]),
              testing::Eq(FontFaceIdentityKey(sheet.fontFaces()[1])));
  EXPECT_THAT(FontFaceIdentityKey(sheet.fontFaces()[0]),
              testing::Eq(FontFaceIdentityKey(sheet.fontFaces()[2])));
}

TEST(StylesheetParser, FontFaceWidthNumericAndMixedRanges) {
  struct Case {
    std::string_view value;
    double minimum;
    double maximum;
  };
  constexpr double kMax = std::numeric_limits<double>::max();
  const std::array<Case, 9> cases = {{{"0%", 0, 0},
                                      {"12.5%", 12.5, 12.5},
                                      {"125% 75%", 75, 125},
                                      {"condensed 125%", 75, 125},
                                      {"125% condensed", 75, 125},
                                      {"50%/**/200%", 50, 200},
                                      {"1e100% 200%", 200, 1e100},
                                      {"1e999% 200%", 200, kMax},
                                      {"expanded\t 150%", 125, 150}}};
  for (const auto& value : cases) {
    SCOPED_TRACE(value.value);
    ParseWarningSink disabled = ParseWarningSink::Disabled();
    const Stylesheet sheet = StylesheetParser::Parse(
        "@font-face { font-family: Test; src: url(font.woff); font-stretch:" +
            std::string(value.value) + "; }",
        disabled);
    ASSERT_THAT(sheet.fontFaces(), testing::SizeIs(1));
    EXPECT_THAT(sheet.fontFaces().front().normalizedFontStretchRange(),
                testing::Pair(value.minimum, value.maximum));
  }
}

TEST(StylesheetParser, FontFaceWidthUpdatesAreAtomicAcrossAlias) {
  for (const std::string_view invalid :
       {"-1%", "100% -1%", "-1e999%", "100 200", "100% 200% 300%", "normal inherit", "calc(100%)",
        "auto", "75% 125%!important"}) {
    SCOPED_TRACE(invalid);
    ParseWarningSink disabled = ParseWarningSink::Disabled();
    const Stylesheet sheet = StylesheetParser::Parse(
        "@font-face { font-family: Test; src: url(font.woff); font-width: 50% 150%; font-stretch:" +
            std::string(invalid) + "; }",
        disabled);
    ASSERT_THAT(sheet.fontFaces(), testing::SizeIs(1));
    EXPECT_THAT(sheet.fontFaces().front().normalizedFontStretchRange(), testing::Pair(50.0, 150.0));
  }
}

TEST(StylesheetParser, FontFaceWidthScalarResetsPreviousRange) {
  ParseWarningSink disabled = ParseWarningSink::Disabled();
  const Stylesheet sheet = StylesheetParser::Parse(R"(
    @font-face { font-family: Test; src: url(font.woff);
      font-stretch: 50% 150%; font-width: condensed; }
    @font-face { font-family: Test; src: url(font.woff);
      font-width: 50% 150%; font-stretch: 90%; }
  )",
                                                   disabled);
  ASSERT_THAT(sheet.fontFaces(), testing::SizeIs(2));
  EXPECT_THAT(sheet.fontFaces()[0].fontStretchPercentRange, testing::Eq(std::nullopt));
  EXPECT_THAT(sheet.fontFaces()[0].fontStretch, testing::Eq(3));
  EXPECT_THAT(sheet.fontFaces()[0].normalizedFontStretchRange(), testing::Pair(75.0, 75.0));
  EXPECT_THAT(sheet.fontFaces()[1].fontStretchPercentRange,
              testing::Optional(testing::Pair(90.0, 90.0)));
}

TEST(StylesheetParser, FontFaceStretchKeywords) {
  constexpr std::array<std::string_view, 9> kWidths = {
      "ultra-condensed", "extra-condensed", "condensed",      "semi-condensed", "normal",
      "semi-expanded",   "expanded",        "extra-expanded", "ultra-expanded"};
  for (std::size_t i = 0; i < kWidths.size(); ++i) {
    SCOPED_TRACE(kWidths[i]);
    ParseWarningSink disabled = ParseWarningSink::Disabled();
    const Stylesheet sheet = StylesheetParser::Parse(
        "@font-face { font-family: Test; src: url(font.woff); font-stretch: " +
            std::string(kWidths[i]) + "; }",
        disabled);
    ASSERT_THAT(sheet.fontFaces(), testing::SizeIs(1));
    EXPECT_EQ(sheet.fontFaces()[0].fontStretch, i + 1);
  }
}

TEST(StylesheetParser, FontFaceDescriptorNamesAndKeywordsAreCaseInsensitive) {
  ParseWarningSink disabled = ParseWarningSink::Disabled();
  const Stylesheet sheet = StylesheetParser::Parse(R"(
    @font-face { font-family: Test; src: url(font.woff);
      FONT-WEIGHT: BoLd; FONT-STYLE: ObLiQuE; FONT-STRETCH: ExPaNdEd; }
  )",
                                                   disabled);
  ASSERT_THAT(sheet.fontFaces(), testing::SizeIs(1));
  EXPECT_EQ(sheet.fontFaces()[0].fontWeight, 700);
  EXPECT_EQ(sheet.fontFaces()[0].fontStyle, 2);
  EXPECT_EQ(sheet.fontFaces()[0].fontStretch, 7);
}

TEST(StylesheetParser, FontFaceInvalidDescriptorsPreserveLastValidValue) {
  ParseWarningSink disabled = ParseWarningSink::Disabled();
  const Stylesheet sheet = StylesheetParser::Parse(R"(
    @font-face { font-family: Test; src: url(font.woff);
      font-weight: bold; font-weight: 500; font-weight: bolder; font-weight: lighter;
      font-weight: 0; font-weight: -1; font-weight: 1001; font-weight: 1e999;
      font-weight: bold garbage; font-weight: "bold"; font-weight: inherit;
      font-weight: normal !important;
      font-style: italic; font-style: oblique; font-style: upright;
      font-style: italic garbage; font-style: initial; font-style: normal !important;
      font-stretch: condensed; font-stretch: expanded; font-stretch: wider;
      font-stretch: narrower; font-stretch: expanded garbage; font-stretch: unset;
      font-stretch: normal !important;
    }
  )",
                                                   disabled);
  ASSERT_THAT(sheet.fontFaces(), testing::SizeIs(1));
  EXPECT_EQ(sheet.fontFaces()[0].fontWeight, 500);
  EXPECT_EQ(sheet.fontFaces()[0].fontStyle, 2);
  EXPECT_EQ(sheet.fontFaces()[0].fontStretch, 7);
}

TEST(StylesheetParser, FontFaceWidthRangeWithUnsupportedStylePreservesStyleDefault) {
  ParseWarningSink disabled = ParseWarningSink::Disabled();
  const Stylesheet sheet = StylesheetParser::Parse(R"(
    @font-face { font-family: Test; src: url(font.woff);
      font-weight: 700 900; font-style: oblique 10deg 20deg; font-stretch: 75% 125%; }
  )",
                                                   disabled);
  ASSERT_THAT(sheet.fontFaces(), testing::SizeIs(1));
  EXPECT_THAT(sheet.fontFaces()[0].normalizedFontWeightRange(), testing::Pair(700, 900));
  EXPECT_EQ(sheet.fontFaces()[0].fontStyle, 0);
  EXPECT_THAT(sheet.fontFaces()[0].normalizedFontStretchRange(), testing::Pair(75.0, 125.0));
}

TEST(StylesheetParser, FontFaceDataUrl) {
  ParseWarningSink disabled = ParseWarningSink::Disabled();
  Stylesheet sheet = StylesheetParser::Parse(R"(
    @font-face {
      font-family: datafont;
      src: url(data:font/woff;base64,dGVzdA==);
    }
  )",
                                             disabled);

  EXPECT_THAT(
      sheet.fontFaces(),
      ElementsAre(FontFaceIs("datafont", ElementsAre(DataFontSourceIs(
                                             "font/woff", ElementsAre('t', 'e', 's', 't'))))));
}

/// Fonts are often referenced with a fragment, which is not part of the data.
TEST(StylesheetParser, FontFaceDataUrlWithFragment) {
  ParseWarningSink disabled = ParseWarningSink::Disabled();
  Stylesheet sheet = StylesheetParser::Parse(R"(
    @font-face {
      font-family: datafont;
      src: url("data:font/woff;base64,dGVzdA==#iefix");
    }
  )",
                                             disabled);

  EXPECT_THAT(
      sheet.fontFaces(),
      ElementsAre(FontFaceIs("datafont", ElementsAre(DataFontSourceIs(
                                             "font/woff", ElementsAre('t', 'e', 's', 't'))))));
}

TEST(StylesheetParser, FontFaceMultipleSourcesAndHints) {
  ParseWarningSink disabled = ParseWarningSink::Disabled();
  Stylesheet sheet = StylesheetParser::Parse(R"(
    @font-face {
      font-family: "Fancy Font";
      src: local(Fancy),local("Fancy Display"),url(font.woff2) format("woff2")
           tech(variations "color-COLRv1"),url("font.otf") format(opentype),url(data:font/woff;base64,dGVzdA==)
           format("woff");
    }
  )",
                                             disabled);

  EXPECT_THAT(
      sheet.fontFaces(),
      ElementsAre(FontFaceIs(
          "Fancy Font", ElementsAre(LocalFontSourceIs("Fancy"), LocalFontSourceIs("Fancy Display"),
                                    UrlFontSourceIs("font.woff2", "woff2",
                                                    ElementsAre(RcString("variations"),
                                                                RcString("color-COLRv1"))),
                                    UrlFontSourceIs("font.otf", "opentype", IsEmpty()),
                                    DataFontSourceIs("woff", ElementsAre('t', 'e', 's', 't'))))));
}

TEST(StylesheetParser, FontFaceSkipsIncompleteRules) {
  ParseWarningSink disabled = ParseWarningSink::Disabled();
  Stylesheet sheet = StylesheetParser::Parse(R"(
    @font-face { font-family: MissingSrc; }
    @font-face { src: url(font.woff); }
    @font-face { font-family: BadUrl; src: url(); }
  )",
                                             disabled);

  EXPECT_TRUE(sheet.fontFaces().empty());
}

TEST(StylesheetParser, FontFaceSrcUrlTokenAndSkippedInvalidSources) {
  ParseWarningSink disabled = ParseWarningSink::Disabled();
  Stylesheet sheet = StylesheetParser::Parse(R"(
    @font-face {
      font-family: TokenFont;
      src: url(font.svg), local(), url(), url(http://example.test/font.woff) format("woff");
    }
    @font-face {
      src: url(orphan.woff);
    }
    @font-face {
      font-family: NoSource;
    }
  )",
                                             disabled);

  EXPECT_THAT(sheet.fontFaces(),
              ElementsAre(FontFaceIs(
                  "TokenFont", ElementsAre(UrlFontSourceIs("font.svg"),
                                           UrlFontSourceIs("http://example.test/font.woff", "woff",
                                                           IsEmpty())))));
}

TEST(StylesheetParser, FontFaceSrcSkipsEmptyEntries) {
  ParseWarningSink disabled = ParseWarningSink::Disabled();
  Stylesheet sheet = StylesheetParser::Parse(R"(
    @font-face {
      font-family: WhitespaceUrl;
      src: local(Fallback),,;
    }
  )",
                                             disabled);

  EXPECT_THAT(sheet.fontFaces(),
              ElementsAre(FontFaceIs("WhitespaceUrl", ElementsAre(LocalFontSourceIs("Fallback")))));
}

TEST(StylesheetParser, FontFaceSrcSkipsInvalidDataUrls) {
  ParseWarningSink disabled = ParseWarningSink::Disabled();
  Stylesheet sheet = StylesheetParser::Parse(R"(
    @font-face {
      font-family: DataUrlFallback;
      src: local(Fallback), url("data:font/woff;base64,not_base64!");
    }
  )",
                                             disabled);

  EXPECT_THAT(
      sheet.fontFaces(),
      ElementsAre(FontFaceIs("DataUrlFallback", ElementsAre(LocalFontSourceIs("Fallback")))));
}

/// The URL Standard removes C0 controls and spaces at the ends, and tabs and newlines anywhere.
TEST(StylesheetParser, FontFaceUrlIgnoresWhiteSpace) {
  for (const std::string_view url :
       {" data:font/woff;base64,dGVzdA==", "\\9 data:font/woff;base64,dGVzdA==",
        "\\a data:font/woff;base64,dGVzdA==", "\\d data:font/woff;base64,dGVzdA==",
        "\\1 data:font/woff;base64,dGVzdA==", "data:font/woff;base64,dGVzdA== ",
        "data:font/woff;base64,dGVzdA==\\9 ", "data:font/woff;base64,dGVzdA==\\a ",
        "da\\a ta:font/woff;base64,dGVzdA==", "data:font/woff;base64,dGVz\\a dA=="}) {
    SCOPED_TRACE(url);
    ParseWarningSink disabled = ParseWarningSink::Disabled();
    const Stylesheet sheet = StylesheetParser::Parse(
        "@font-face { font-family: datafont; src: url(\"" + std::string(url) + "\"); }", disabled);
    EXPECT_THAT(
        sheet.fontFaces(),
        ElementsAre(FontFaceIs("datafont", ElementsAre(DataFontSourceIs(
                                               "font/woff", ElementsAre('t', 'e', 's', 't'))))));
  }
}

TEST(StylesheetParser, FontFaceLongDataUrlIgnoresWhiteSpace) {
  // Longer than the limit of 4096 bytes for an external URL.
  const std::string data = "data:font/woff,test" + std::string(5000, 'A');
  for (const auto& [before, after] :
       std::initializer_list<std::pair<const char*, const char*>>{{"", ""},
                                                                  {" ", ""},
                                                                  {"\\9 ", ""},
                                                                  {"\\a ", ""},
                                                                  {"", " "},
                                                                  {"", "\\9 "},
                                                                  {"", "\\a "}}) {
    SCOPED_TRACE(testing::Message() << "before '" << before << "', after '" << after << "'");
    ParseWarningSink disabled = ParseWarningSink::Disabled();
    const Stylesheet sheet =
        StylesheetParser::Parse("@font-face { font-family: datafont; src: url(\"" +
                                    std::string(before) + data + after + "\"); }",
                                disabled);
    EXPECT_THAT(sheet.fontFaces(),
                ElementsAre(FontFaceIs("datafont", ElementsAre(DataFontSourceIs(
                                                       "font/woff", testing::SizeIs(5004))))));
  }
}

TEST(StylesheetParser, FontFaceUrlOfOnlyWhiteSpaceIsNoSource) {
  ParseWarningSink disabled = ParseWarningSink::Disabled();
  const Stylesheet sheet = StylesheetParser::Parse(
      R"(@font-face { font-family: blank; src: local(Fallback),url(" \9 "); })", disabled);
  EXPECT_THAT(sheet.fontFaces(),
              ElementsAre(FontFaceIs("blank", ElementsAre(LocalFontSourceIs("Fallback")))));
}

/// The sources of the only font face in a rule with the `src` descriptor \p src.
std::vector<FontFaceSource> ParseFontSources(std::string_view src) {
  ParseWarningSink disabled = ParseWarningSink::Disabled();
  const Stylesheet sheet = StylesheetParser::Parse(
      "@font-face { font-family: list; src: " + std::string(src) + "; }", disabled);
  EXPECT_THAT(sheet.fontFaces(), testing::SizeIs(1));
  return sheet.fontFaces().empty() ? std::vector<FontFaceSource>() : sheet.fontFaces()[0].sources;
}

TEST(StylesheetParser, FontFaceSrcAllowsWhiteSpaceAroundEntries) {
  for (const std::string_view src :
       {"local(A),url(b.woff)", "local(A), url(b.woff)", "local(A) , url(b.woff)",
        "local(A),\n    url(b.woff)", "local(A),/* next */url(b.woff)",
        "local(A), /* next */ url(b.woff)", "local(A), url(\"b.woff\")"}) {
    SCOPED_TRACE(src);
    EXPECT_THAT(ParseFontSources(src),
                ElementsAre(LocalFontSourceIs("A"), UrlFontSourceIs("b.woff")));
  }
}

TEST(StylesheetParser, FontFaceSrcAllowsWhiteSpaceInsideFunctions) {
  for (const std::string_view src : {"local( A ),url(b.woff)", "local( \"A\" ),url(b.woff)",
                                     "local(A),url( b.woff )", "local(A),url( \"b.woff\" )"}) {
    SCOPED_TRACE(src);
    EXPECT_THAT(ParseFontSources(src),
                ElementsAre(LocalFontSourceIs("A"), UrlFontSourceIs("b.woff")));
  }
}

TEST(StylesheetParser, FontFaceSrcKeepsEntriesWithHints) {
  const auto urlIs = [](std::string_view url) {
    return Field("payload", &FontFaceSource::payload, VariantWith<RcString>(Eq(RcString(url))));
  };
  EXPECT_THAT(ParseFontSources("url(a.woff2) format(\"woff2\") tech(variations), "
                               "url(b.woff) format( \"woff\" ), url(c.ttf) format(truetype)"),
              ElementsAre(urlIs("a.woff2"), urlIs("b.woff"), urlIs("c.ttf")));
}

TEST(StylesheetParser, FontFaceSrcDropsOnlyInvalidEntries) {
  EXPECT_THAT(ParseFontSources("url(a.woff), local(), bogus, url(), url(b.woff)"),
              ElementsAre(UrlFontSourceIs("a.woff"), UrlFontSourceIs("b.woff")));
}

TEST(StylesheetParser, FontFaceUnicodeRangeParsesValidRanges) {
  ParseWarningSink disabled = ParseWarningSink::Disabled();
  const Stylesheet sheet = StylesheetParser::Parse(R"(
    @font-face {
      font-family: Subset;
      src: url("subset.woff2");
      unicode-range: U+0025-00FF, U+4??, U+00A5, u+1e00-1eff, U+1e2;
    }
  )",
                                                   disabled);

  ASSERT_THAT(sheet.fontFaces(), testing::SizeIs(1));
  EXPECT_THAT(sheet.fontFaces()[0].unicodeRange,
              ElementsAre(UnicodeRange{0x0025, 0x00FF}, UnicodeRange{0x0400, 0x04FF},
                          UnicodeRange{0x00A5, 0x00A5}, UnicodeRange{0x1E00, 0x1EFF},
                          UnicodeRange{0x01E2, 0x01E2}));
}

TEST(StylesheetParser, FontFaceUnicodeRangeRejectsInvalidDescriptors) {
  for (const std::string_view invalid :
       {"U+00FF-0025", "U+110000", "U+0-110000", "U+1234567", "U+4?1", "U+0041, bogus",
        "U+0041 !important", "0041", "U+ 0041"}) {
    SCOPED_TRACE(invalid);
    ParseWarningSink disabled = ParseWarningSink::Disabled();
    const Stylesheet sheet = StylesheetParser::Parse(
        "@font-face { font-family: Bad; src: local(Bad); unicode-range: " + std::string(invalid) +
            "; }",
        disabled);
    ASSERT_THAT(sheet.fontFaces(), testing::SizeIs(1));
    EXPECT_THAT(sheet.fontFaces()[0].unicodeRange, IsEmpty());
  }
}

TEST(StylesheetParser, FontFaceFontDisplayParsesKeywordsAndRejectsInvalid) {
  const std::array<std::pair<std::string_view, FontDisplay>, 5> kCases = {{
      {"auto", FontDisplay::Auto},
      {"BLOCK", FontDisplay::Block},
      {"swap", FontDisplay::Swap},
      {"Fallback", FontDisplay::Fallback},
      {"optional", FontDisplay::Optional},
  }};
  for (const auto& [keyword, expected] : kCases) {
    SCOPED_TRACE(keyword);
    ParseWarningSink disabled = ParseWarningSink::Disabled();
    const Stylesheet sheet = StylesheetParser::Parse(
        "@font-face { font-family: Disp; src: local(Disp); font-display: " + std::string(keyword) +
            "; }",
        disabled);
    ASSERT_THAT(sheet.fontFaces(), testing::SizeIs(1));
    EXPECT_EQ(sheet.fontFaces()[0].fontDisplay, expected);
  }

  for (const std::string_view invalid : {"bogus", "swap block", "swap !important"}) {
    SCOPED_TRACE(invalid);
    ParseWarningSink disabled = ParseWarningSink::Disabled();
    const Stylesheet sheet = StylesheetParser::Parse(
        "@font-face { font-family: Disp; src: local(Disp); font-display: " + std::string(invalid) +
            "; }",
        disabled);
    ASSERT_THAT(sheet.fontFaces(), testing::SizeIs(1));
    EXPECT_EQ(sheet.fontFaces()[0].fontDisplay, FontDisplay::Auto);
  }
}

TEST(StylesheetParser, FontFaceSrcKeepsStringUrlAndIdentFormat) {
  ParseWarningSink disabled = ParseWarningSink::Disabled();
  Stylesheet sheet = StylesheetParser::Parse(R"(
    @font-face {
      font-family: urlfallback;
      src: url("font-string.woff") format(opentype);
    }
  )",
                                             disabled);

  EXPECT_THAT(
      sheet.fontFaces(),
      ElementsAre(FontFaceIs(
          "urlfallback", ElementsAre(UrlFontSourceIs("font-string.woff", "opentype", IsEmpty())))));
}

auto SourceRangeIs(const SourceRange& expected) {
  return AllOf(Field("start", &SourceRange::start, Eq(expected.start)),
               Field("end", &SourceRange::end, Eq(expected.end)));
}

TEST(StylesheetTextEdit, RebasedTypedValuesEqualAFullParse) {
  constexpr std::string_view before = "g{opacity:0.5} rect{fill:red} :not(:is(.a)){x:calc(1 + 2)}";
  const std::size_t start = before.find("red");
  std::string after(before);
  after.replace(start, 3, "purple");
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  const Stylesheet original = StylesheetParser::Parse(before, warnings);
  const auto updated = StylesheetParser::TryReparseTextEdit(original, before, after, {start, 3, 6});
  ASSERT_THAT(updated, testing::Optional(testing::_));
  const Stylesheet full = StylesheetParser::Parse(after, warnings);
  ASSERT_EQ(updated->rules().size(), full.rules().size());
  for (std::size_t i = 0; i < full.rules().size(); ++i) {
    const auto& actual = updated->rules()[i];
    const auto& expected = full.rules()[i];
    EXPECT_THAT(actual.ruleSourceRange, SourceRangeIs(expected.ruleSourceRange));
    EXPECT_THAT(actual.selectorSourceRange, SourceRangeIs(expected.selectorSourceRange));
    EXPECT_THAT(actual.declarations, testing::ElementsAreArray(expected.declarations));
  }
  EXPECT_EQ(updated->securityStats().componentValues, full.securityStats().componentValues);
}

TEST(StylesheetTextEdit, LeadingCommentEditKeepsCommentedRulesInactive) {
  constexpr std::string_view before = "/* outer /* quiet */ rect { fill: red; }";
  constexpr std::string_view replacement = "circle { fill: blue; } /*";
  const std::size_t start = before.find("/*", 2);
  std::string after(before);
  after.replace(start, 2, replacement);
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  const Stylesheet original = StylesheetParser::Parse(before, warnings);
  const auto updated =
      StylesheetParser::TryReparseTextEdit(original, before, after, {start, 2, replacement.size()});
  ASSERT_THAT(updated, testing::Optional(testing::_));
  const Stylesheet full = StylesheetParser::Parse(after, warnings);
  ASSERT_THAT(full.rules(), testing::SizeIs(1));
  ASSERT_THAT(updated->rules(), testing::SizeIs(1));
  EXPECT_THAT(updated->rules().front().ruleSourceRange,
              SourceRangeIs(full.rules().front().ruleSourceRange));
  EXPECT_THAT(updated->rules().front().selectorSourceRange,
              SourceRangeIs(full.rules().front().selectorSourceRange));
  EXPECT_THAT(updated->rules().front().declarations,
              ElementsAreArray(full.rules().front().declarations));
}

TEST(StylesheetTextEdit, ExposingLeadingCharsetKeepsFreshParseAccounting) {
  constexpr std::string_view removed = "rect{fill:red}";
  constexpr std::string_view after = "@charset \"UTF-8\";\ncircle{fill:blue}";
  const std::string before = std::string(removed) + std::string(after);
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  const Stylesheet original = StylesheetParser::Parse(before, warnings);
  const auto check = [&](const Stylesheet& previous, std::string_view oldSource,
                         std::string_view newSource, StylesheetParser::TextEdit edit,
                         std::size_t rawRules) {
    const auto incremental =
        StylesheetParser::TryReparseTextEdit(previous, oldSource, newSource, edit);
    const Stylesheet fresh = StylesheetParser::Parse(newSource, warnings);
    EXPECT_EQ(fresh.securityStats().rawRules, rawRules);
    EXPECT_THAT(incremental, testing::Eq(std::nullopt));
    const auto& actual = incremental ? *incremental : fresh;
    EXPECT_EQ(actual.securityStats().rawRules, fresh.securityStats().rawRules);
    EXPECT_EQ(actual.securityStats().componentValues, fresh.securityStats().componentValues);
    EXPECT_EQ(actual.securityStats().declarations, fresh.securityStats().declarations);
    ASSERT_THAT(actual.rules(), testing::SizeIs(fresh.rules().size()));
    for (std::size_t index = 0; index < fresh.rules().size(); ++index) {
      SCOPED_TRACE(index);
      EXPECT_THAT(actual.rules()[index].ruleSourceRange,
                  SourceRangeIs(fresh.rules()[index].ruleSourceRange));
      EXPECT_THAT(actual.rules()[index].declarations,
                  ElementsAreArray(fresh.rules()[index].declarations));
    }
  };
  check(original, before, after, {0, removed.size(), 0}, 1);
  check(StylesheetParser::Parse(after, warnings), after, before, {0, 0, removed.size()}, 3);
}

TEST(StylesheetTextEdit, ReachingRawRuleLimitRequiresFullParse) {
  constexpr std::string_view before = "rect{fill:red}";
  constexpr std::string_view added = "circle{stroke:blue} \n";
  const std::string after = std::string(before) + std::string(added);
  constexpr StylesheetParser::TextEdit edit{before.size(), 0, added.size()};
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  const Stylesheet parsed = StylesheetParser::Parse(before, warnings);
  const Stylesheet fresh = StylesheetParser::Parse(after, warnings);
  const auto withRawCount = [&](std::size_t count) {
    auto stats = parsed.securityStats();
    stats.rawRules = count;
    return Stylesheet(std::vector<SelectorRule>(parsed.rules().begin(), parsed.rules().end()), {},
                      stats);
  };

  // Seed only the aggregate count. The real rule window needs just one short insertion.
  const auto below = StylesheetParser::TryReparseTextEdit(
      withRawCount(RuleParser::kMaximumRules - 2), before, after, edit);
  ASSERT_THAT(below, testing::Optional(testing::_));
  EXPECT_EQ(below->securityStats().rawRules, RuleParser::kMaximumRules - 1);
  ASSERT_THAT(below->rules(), testing::SizeIs(fresh.rules().size()));
  EXPECT_THAT(below->rules().back().declarations,
              ElementsAreArray(fresh.rules().back().declarations));

  const auto atLimit = StylesheetParser::TryReparseTextEdit(
      withRawCount(RuleParser::kMaximumRules - 1), before, after, edit);
  EXPECT_THAT(atLimit, testing::Eq(std::nullopt));
}

TEST(StylesheetTextEdit, UnterminatedRuleFallsBack) {
  constexpr std::string_view before = "rect{fill:red} circle{fill:blue}";
  const std::size_t start = before.find('}');
  std::string after(before);
  after.erase(start, 1);
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  const Stylesheet original = StylesheetParser::Parse(before, warnings);
  EXPECT_THAT(StylesheetParser::TryReparseTextEdit(original, before, after, {start, 1, 0}),
              testing::Eq(std::nullopt));
}

TEST(StylesheetParser, IncrementalEditRelocatesNestedCustomPropertyTokens) {
  constexpr std::string_view before =
      "rect { fill: red; } circle { --payload: f([red]); fill: var(--payload, blue); }";
  const std::size_t start = before.find("red");
  std::string after(before);
  after.replace(start, 3, "purple");
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  const Stylesheet original = StylesheetParser::Parse(before, warnings);
  const auto incremental =
      StylesheetParser::TryReparseTextEdit(original, before, after, {start, 3, 6});
  ASSERT_THAT(incremental, testing::Optional(testing::_));
  const Stylesheet fresh = StylesheetParser::Parse(after, warnings);
  ASSERT_THAT(incremental->rules(), testing::SizeIs(2));
  ASSERT_THAT(fresh.rules(), testing::SizeIs(2));
  const auto& declarations = incremental->rules()[1].declarations;
  const auto& freshDeclarations = fresh.rules()[1].declarations;
  ASSERT_THAT(declarations, testing::SizeIs(2));
  ASSERT_THAT(freshDeclarations, testing::SizeIs(2));
  EXPECT_THAT(declarations, ElementsAreArray(freshDeclarations));
  const auto nestedOffset = [](const Declaration& declaration) {
    const auto& function = declaration.values.front().get<Function>();
    const auto& block = function.values.front().get<SimpleBlock>();
    return block.values.front().sourceOffset();
  };
  EXPECT_THAT(nestedOffset(declarations[0]), Eq(nestedOffset(freshDeclarations[0])));
  EXPECT_EQ(declarations[1].variableReferences, VariableReferences::Valid);
}

TEST(StylesheetParser, IncrementalEditLeavesLayeredStylesheetsToFullParse) {
  constexpr std::string_view before = "@layer reset, palette; rect { fill: red; }";
  const std::size_t start = before.find("red");
  std::string after(before);
  after.replace(start, 3, "blue");
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  const Stylesheet original = StylesheetParser::Parse(before, warnings);
  ASSERT_THAT(original.layers(), testing::NotNull());
  EXPECT_THAT(StylesheetParser::TryReparseTextEdit(original, before, after, {start, 3, 4}),
              testing::Eq(std::nullopt));
}

TEST(StylesheetParser, IncrementalDeletionCannotHideNewlyEligibleImport) {
  constexpr std::string_view first = "rect { fill: red; }";
  constexpr std::string_view after = "@import 'theme.css'; circle { fill: blue; }";
  const std::string before = std::string(first) + std::string(after);
  ParseWarningSink warnings = ParseWarningSink::Disabled();
  const Stylesheet original = StylesheetParser::Parse(before, warnings);
  EXPECT_THAT(original.imports(), IsEmpty());
  EXPECT_THAT(original.securityStats().hasImportRule, testing::IsTrue());
  EXPECT_THAT(StylesheetParser::TryReparseTextEdit(original, before, after, {0, first.size(), 0}),
              testing::Eq(std::nullopt));

  const Stylesheet fresh = StylesheetParser::Parse(after, warnings);
  EXPECT_THAT(fresh.imports(), ElementsAre(ImportIs("theme.css", 0)));
  ASSERT_THAT(fresh.rules(), testing::SizeIs(1));
  EXPECT_THAT(fresh.rules()[0].ruleSourceRange.start, Eq(FileOffset::Offset(after.find("circle"))));
  EXPECT_THAT(fresh.rules()[0].selectorSourceRange.end,
              Eq(FileOffset::Offset(after.find("circle") + std::string_view("circle").size())));
}

TEST(StylesheetParser, RetainsFontFacesInNestedLayers) {
  ParseWarningSink warnings;
  const auto stylesheet = StylesheetParser::Parse(R"css(
    @font-face { font-family: Outside; src: local("Outside"); }
    @layer theme {
      @layer text { @font-face { font-family: Inside; src: local("Inside"); } }
      @font-face { font-family: Parent; src: local("Parent"); }
    }
    @font-face { font-family: Later; src: local("Later"); }
  )css",
                                                  warnings);
  ASSERT_THAT(stylesheet.fontFaces(), testing::SizeIs(4));
  EXPECT_THAT(stylesheet.fontFaces(),
              ElementsAre(Field("familyName", &FontFace::familyName, Eq("Outside")),
                          Field("familyName", &FontFace::familyName, Eq("Inside")),
                          Field("familyName", &FontFace::familyName, Eq("Parent")),
                          Field("familyName", &FontFace::familyName, Eq("Later"))));
  ASSERT_THAT(stylesheet.layers(), testing::NotNull());
  EXPECT_THAT(stylesheet.layers()->fontFaceLayers, ElementsAre(kUnlayered, 1, 0, kUnlayered));
  EXPECT_THAT(warnings.warnings(), IsEmpty());
}

TEST(StylesheetParser, NestedStyleRulesAndBlockContents) {
  ParseWarningSink warnings;
  const Stylesheet stylesheet = StylesheetParser::Parse(R"css(
    g {
      fill: red;
      & rect { stroke: blue; }
      circle { opacity: 0.5; }
      > path { stroke-width: 2px; }
      stroke: green;
    }
  )css",
                                                        warnings);
  EXPECT_THAT(warnings.warnings(), IsEmpty());
  EXPECT_TRUE(stylesheet.securityStats().hasNestedRule);
  ASSERT_THAT(stylesheet.rules(), testing::SizeIs(5));
  EXPECT_THAT(stylesheet.rules()[0].declarations,
              ElementsAre(DeclarationIs("fill", ElementsAre(TokenIsIdent("red")))));
  EXPECT_THAT(stylesheet.rules()[1].declarations,
              ElementsAre(DeclarationIs("stroke", ElementsAre(TokenIsIdent("blue")))));
  EXPECT_THAT(stylesheet.rules()[2].declarations,
              ElementsAre(DeclarationIs(
                  "opacity", ElementsAre(TokenIsNumber(0.5, "0.5", NumberType::Number)))));
  EXPECT_THAT(stylesheet.rules()[3].declarations,
              ElementsAre(DeclarationIs("stroke-width", testing::_)));
  EXPECT_THAT(stylesheet.rules()[4].declarations,
              ElementsAre(DeclarationIs("stroke", ElementsAre(TokenIsIdent("green")))));
}

TEST(StylesheetParser, NestedMediaAndSupportsInsideStyleRules) {
  ParseWarningSink warnings;
  StylesheetParserOptions options;
  options.media.viewportSize.x = 50.0;
  options.supportsDeclaration = [](const Declaration& decl) { return decl.name == "fill"; };

  Stylesheet stylesheet = StylesheetParser::Parse(R"css(
    rect {
      fill: red;
      @media (min-width: 100px) {
        fill: green;
        &.special { stroke: blue; }
      }
      @supports (fill: red) {
        opacity: 0.5;
      }
      @supports (unsupported: 1) {
        opacity: 0.1;
      }
    }
  )css",
                                                  warnings, options);
  EXPECT_THAT(warnings.warnings(), IsEmpty());
  ASSERT_THAT(stylesheet.rules(), testing::SizeIs(2));
  EXPECT_THAT(stylesheet.rules()[0].declarations,
              ElementsAre(DeclarationIs("fill", ElementsAre(TokenIsIdent("red")))));
  EXPECT_THAT(stylesheet.rules()[1].declarations,
              ElementsAre(DeclarationIs(
                  "opacity", ElementsAre(TokenIsNumber(0.5, "0.5", NumberType::Number)))));

  MediaEnvironment wide;
  wide.viewportSize.x = 200.0;
  EXPECT_TRUE(StylesheetParser::ApplyMediaEnvironment(stylesheet, wide));
  ASSERT_THAT(stylesheet.rules(), testing::SizeIs(4));
  EXPECT_THAT(stylesheet.rules()[1].declarations,
              ElementsAre(DeclarationIs("fill", ElementsAre(TokenIsIdent("green")))));
  EXPECT_THAT(stylesheet.rules()[2].declarations,
              ElementsAre(DeclarationIs("stroke", ElementsAre(TokenIsIdent("blue")))));
}

TEST(StylesheetParser, NestedRuleSpecificityUsesMaxParentSpecificity) {
  ParseWarningSink warnings;
  const Stylesheet stylesheet =
      StylesheetParser::Parse("#a, .b { & rect { fill: green; } }", warnings);
  EXPECT_THAT(warnings.warnings(), IsEmpty());
  ASSERT_THAT(stylesheet.rules(), testing::SizeIs(1));
  EXPECT_EQ(Specificity(stylesheet.rules()[0].selector.maxSpecificity()),
            Specificity::FromABC(1, 0, 1));
}

TEST(StylesheetParser, NestedRulesEnforceDepthAndExpansionLimits) {
  std::string deep;
  for (std::size_t i = 0; i <= Stylesheet::kMaximumNestingDepth + 2; ++i) {
    deep += "g { ";
  }
  deep += "fill: red;";
  for (std::size_t i = 0; i <= Stylesheet::kMaximumNestingDepth + 2; ++i) {
    deep += " }";
  }
  ParseWarningSink warnings;
  const Stylesheet deepSheet = StylesheetParser::Parse(deep, warnings);
  EXPECT_TRUE(deepSheet.securityStats().rejected);

  std::string exponential = "a { ";
  for (std::size_t i = 0; i < 16; ++i) {
    exponential += "& & { ";
  }
  exponential += "fill: red;";
  for (std::size_t i = 0; i < 17; ++i) {
    exponential += " }";
  }
  const Stylesheet expSheet = StylesheetParser::Parse(exponential, warnings);
  EXPECT_TRUE(expSheet.securityStats().rejected);
}

TEST(StylesheetParser, TryReparseTextEditFallsBackOnNestedRules) {
  const std::string before = "g { & rect { fill: red; } }";
  const std::string after = "g { & rect { fill: blue; } }";
  ParseWarningSink warnings;
  const Stylesheet original = StylesheetParser::Parse(before, warnings);
  EXPECT_TRUE(original.securityStats().hasNestedRule);
  const std::size_t offset = before.find("red");
  EXPECT_EQ(StylesheetParser::TryReparseTextEdit(original, before, after, {offset, 3, 4}),
            std::nullopt);
}

TEST(StylesheetParser, TryReparseTextEditFallsBackOnNamespaceRules) {
  const std::string before = "@namespace svg url(http://www.w3.org/2000/svg); rect { fill: red; }";
  const std::string after = "@namespace svg url(http://www.w3.org/2000/svg); rect { fill: blue; }";
  ParseWarningSink warnings;
  const Stylesheet original = StylesheetParser::Parse(before, warnings);
  EXPECT_TRUE(original.securityStats().hasNamespaceRule);
  const std::size_t offset = before.find("red");
  EXPECT_EQ(StylesheetParser::TryReparseTextEdit(original, before, after, {offset, 3, 4}),
            std::nullopt);
}

TEST(StylesheetParser, NamespaceOrderingAndForgivingSelectorFiltering) {
  StylesheetParserOptions options;
  options.supportsDeclaration = [](const Declaration&) { return true; };

  // @namespace after a style rule or nested in block at-rules is rejected and warns.
  for (const std::string_view source : {
           "rect { fill: red; } @namespace p url(urn:a); p|rect { fill: blue; }",
           "@media all { @namespace p url(urn:a); p|rect { fill: blue; } }",
           "@supports (fill: red) { @namespace p url(urn:a); p|rect { fill: blue; } }",
           "@layer base { @namespace p url(urn:a); p|rect { fill: blue; } }",
       }) {
    SCOPED_TRACE(source);
    ParseWarningSink warnings;
    const Stylesheet sheet = StylesheetParser::Parse(source, warnings, options);
    EXPECT_TRUE(sheet.securityStats().hasNamespaceRule);
    EXPECT_THAT(warnings.warnings(),
                testing::Contains(ParseErrorIs(testing::HasSubstr("undeclared namespace"))));
  }

  // :is() and :where() drop only members with undeclared prefixes; :not() drops the whole rule.
  {
    ParseWarningSink warnings;
    const Stylesheet sheet = StylesheetParser::Parse(
        "@namespace ok url(urn:ok);"
        ":is(ok|rect, bad|circle) { fill: green; }"
        ":where(bad|circle, ok|rect) { opacity: 0.5; }"
        ":not(bad|circle) { stroke: red; }",
        warnings);
    ASSERT_EQ(sheet.rules().size(), 2u);
    EXPECT_THAT(warnings.warnings(),
                testing::Contains(ParseErrorIs(testing::HasSubstr("undeclared namespace"))));
  }
}

TEST(StylesheetParser, DefaultNamespaceImplicitUniversalPreservesSpecificity) {
  ParseWarningSink warnings;
  const Stylesheet sheet = StylesheetParser::Parse(
      "@namespace \"urn:foreign\";"
      ".hit { fill: red; }"
      "#target { fill: green; }"
      "[data-x] { fill: blue; }"
      ":is(.hit) { fill: orange; }"
      ":not(.hit) { fill: yellow; }"
      "a.hit { fill: purple; }",
      warnings);
  ASSERT_EQ(sheet.rules().size(), 6u);
  EXPECT_EQ(Specificity(sheet.rules()[0].selector.maxSpecificity()), Specificity::FromABC(0, 1, 0));
  EXPECT_EQ(Specificity(sheet.rules()[1].selector.maxSpecificity()), Specificity::FromABC(1, 0, 0));
  EXPECT_EQ(Specificity(sheet.rules()[2].selector.maxSpecificity()), Specificity::FromABC(0, 1, 0));
  EXPECT_EQ(Specificity(sheet.rules()[3].selector.maxSpecificity()), Specificity::FromABC(0, 1, 0));
  EXPECT_EQ(Specificity(sheet.rules()[4].selector.maxSpecificity()), Specificity::FromABC(0, 1, 0));
  EXPECT_EQ(Specificity(sheet.rules()[5].selector.maxSpecificity()), Specificity::FromABC(0, 1, 1));
}

}  // namespace donner::css::parser
