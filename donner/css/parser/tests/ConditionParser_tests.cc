#include "donner/css/parser/ConditionParser.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <string_view>

#include "donner/css/parser/ValueParser.h"

using testing::Eq;
using testing::Optional;

namespace donner::css::parser {
namespace {

/// How a media query list evaluates: whether it matches, and whether part of it is unknown.
enum class Media { Matches, DoesNotMatch, UnknownMatches, UnknownDoesNotMatch };

struct MediaCase {
  std::string_view query;
  Media expected;
};

Media Evaluate(std::string_view query, const MediaEnvironment& environment) {
  const MediaQueryResult result = EvaluateMediaQueryList(query, environment);
  if (result.hasUnknownPart) {
    return result.matches ? Media::UnknownMatches : Media::UnknownDoesNotMatch;
  }
  return result.matches ? Media::Matches : Media::DoesNotMatch;
}

/// A landscape viewport, 800 by 600 CSS pixels.
MediaEnvironment Landscape() {
  return {.viewportSize = Vector2d(800.0, 600.0)};
}

void ExpectMedia(const MediaEnvironment& environment, std::initializer_list<MediaCase> cases) {
  for (const MediaCase& testCase : cases) {
    EXPECT_THAT(Evaluate(testCase.query, environment), Eq(testCase.expected)) << testCase.query;
  }
}

TEST(ConditionParser, MediaTypes) {
  ExpectMedia(Landscape(), {
                               {"", Media::Matches},
                               {"  /* comment */ ", Media::Matches},
                               {"all", Media::Matches},
                               {"screen", Media::Matches},
                               {"SCREEN", Media::Matches},
                               {"only screen", Media::Matches},
                               {"print", Media::DoesNotMatch},
                               {"not print", Media::Matches},
                               {"not screen", Media::DoesNotMatch},
                               {"tv", Media::DoesNotMatch},
                               {"not tv", Media::Matches},
                           });
  ExpectMedia({.settings = {.mediaType = MediaType::Print}}, {
                                                                  {"all", Media::Matches},
                                                                  {"print", Media::Matches},
                                                                  {"screen", Media::DoesNotMatch},
                                                              });
}

TEST(ConditionParser, MediaQueryCombinations) {
  ExpectMedia(Landscape(),
              {
                  {"screen and (width: 800px)", Media::Matches},
                  {"screen and (width: 800px) and (height: 1px)", Media::DoesNotMatch},
                  {"not screen and (width: 1px)", Media::Matches},
                  {"screen and not (width: 1px)", Media::Matches},
                  {"(width: 1px) or (height: 600px)", Media::Matches},
                  {"(width: 800px) and (height: 600px)", Media::Matches},
                  {"not (width: 1px)", Media::Matches},
                  {"((width: 1px) or (not (height: 1px))) and (width: 800px)", Media::Matches},
                  {"print, screen", Media::Matches},
                  {"print, (width: 1px)", Media::DoesNotMatch},
                  {"NOT (WIDTH: 1PX)", Media::Matches},
              });
}

TEST(ConditionParser, MalformedQueryOnlyDropsItself) {
  ExpectMedia(Landscape(), {
                               {"(width: 800px) and or", Media::UnknownDoesNotMatch},
                               {"(width: 800px) and or, screen", Media::UnknownMatches},
                               {",", Media::UnknownDoesNotMatch},
                               {"screen,", Media::UnknownMatches},
                               {"or", Media::UnknownDoesNotMatch},
                               {"not or", Media::UnknownDoesNotMatch},
                               {"layer", Media::UnknownDoesNotMatch},
                               {"screen print", Media::UnknownDoesNotMatch},
                               {"not not screen", Media::UnknownDoesNotMatch},
                               {"screen or (width: 800px)", Media::UnknownDoesNotMatch},
                               {"screen and (width: 800px) or (width: 1px)",
                                Media::UnknownDoesNotMatch},
                               // `and` and `or` cannot be mixed without parentheses.
                               {"(width: 800px) and (height: 600px) or (width: 800px)",
                                Media::UnknownDoesNotMatch},
                               {"(width: 800px)(height: 600px)", Media::UnknownDoesNotMatch},
                               {"[width: 800px]", Media::UnknownDoesNotMatch},
                               {"800px", Media::UnknownDoesNotMatch},
                           });
}

TEST(ConditionParser, UnknownFeaturesUseThreeValuedLogic) {
  ExpectMedia(Landscape(), {
                               {"(unknown-feature)", Media::UnknownDoesNotMatch},
                               {"not (unknown-feature)", Media::UnknownDoesNotMatch},
                               {"not (unknown-feature: 1)", Media::UnknownDoesNotMatch},
                               {"not (orientation: sideways)", Media::UnknownDoesNotMatch},
                               {"not (width: red)", Media::UnknownDoesNotMatch},
                               {"not future(1)", Media::UnknownDoesNotMatch},
                               {"not ()", Media::UnknownDoesNotMatch},
                               {"(unknown-feature) or (width: 800px)", Media::UnknownMatches},
                               {"(unknown-feature) and (width: 800px)", Media::UnknownDoesNotMatch},
                               {"not ((unknown-feature) and (width: 1px))", Media::UnknownMatches},
                               {"not screen and (unknown-feature)", Media::UnknownDoesNotMatch},
                               // The type is false, so the unknown feature does not matter.
                               {"not print and (unknown-feature)", Media::UnknownMatches},
                               {"(unknown-feature), screen", Media::UnknownMatches},
                           });
}

TEST(ConditionParser, LengthFeatures) {
  ExpectMedia(Landscape(), {
                               {"(width)", Media::Matches},
                               {"(min-width: 800px)", Media::Matches},
                               {"(min-width: 801px)", Media::DoesNotMatch},
                               {"(max-width: 800px)", Media::Matches},
                               {"(max-width: 799px)", Media::DoesNotMatch},
                               {"(min-width: 0)", Media::Matches},
                               {"(min-width: -1px)", Media::Matches},
                               {"(width: calc(700px + 100px))", Media::Matches},
                               {"(height: 6.25in)", Media::Matches},
                               // Relative lengths use the initial font size, 16px.
                               {"(width: 50em)", Media::Matches},
                               {"(width: 50rem)", Media::Matches},
                               {"(width: 100vw)", Media::Matches},
                               {"(device-width: 800px)", Media::Matches},
                               {"(max-device-height: 599px)", Media::DoesNotMatch},
                               {"(width: 800)", Media::UnknownDoesNotMatch},
                               {"(width: 100%)", Media::UnknownDoesNotMatch},
                               {"(width: 1px 2px)", Media::UnknownDoesNotMatch},
                               {"(width:)", Media::UnknownDoesNotMatch},
                               {"(min-width)", Media::UnknownDoesNotMatch},
                           });
}

TEST(ConditionParser, RangeSyntax) {
  ExpectMedia(Landscape(), {
                               {"(width = 800px)", Media::Matches},
                               {"(width >= 800px)", Media::Matches},
                               {"(width > 800px)", Media::DoesNotMatch},
                               {"(width <= 800px)", Media::Matches},
                               {"(width < 800px)", Media::DoesNotMatch},
                               {"(700px < width)", Media::Matches},
                               {"(900px < width)", Media::DoesNotMatch},
                               {"(1px <= width < 100000px)", Media::Matches},
                               {"(1px<=width<800px)", Media::DoesNotMatch},
                               {"(900px > width >= 800px)", Media::Matches},
                               {"(1px < width > 2px)", Media::UnknownDoesNotMatch},
                               {"(1px = width = 2px)", Media::UnknownDoesNotMatch},
                               {"(1px < width = 800px)", Media::UnknownDoesNotMatch},
                               {"(width < = 800px)", Media::UnknownDoesNotMatch},
                               {"(1px < 2px)", Media::UnknownDoesNotMatch},
                               {"(1px < width < 2px < 3px)", Media::UnknownDoesNotMatch},
                               {"(min-width > 1px)", Media::UnknownDoesNotMatch},
                               {"(width >)", Media::UnknownDoesNotMatch},
                           });
}

TEST(ConditionParser, RatioAndOrientation) {
  ExpectMedia(Landscape(), {
                               {"(aspect-ratio: 4/3)", Media::Matches},
                               {"(aspect-ratio: 800 / 600)", Media::Matches},
                               {"(min-aspect-ratio: 1)", Media::Matches},
                               {"(aspect-ratio > 3/2)", Media::DoesNotMatch},
                               {"(max-aspect-ratio: 1/0)", Media::Matches},
                               {"(aspect-ratio: 4/)", Media::UnknownDoesNotMatch},
                               {"(aspect-ratio: -4/3)", Media::UnknownDoesNotMatch},
                               {"(device-aspect-ratio: 4/3)", Media::Matches},
                               {"(orientation)", Media::Matches},
                               {"(orientation: landscape)", Media::Matches},
                               {"(orientation: Portrait)", Media::DoesNotMatch},
                               {"(min-orientation: portrait)", Media::UnknownDoesNotMatch},
                               {"(orientation > portrait)", Media::UnknownDoesNotMatch},
                           });
  // A square viewport is portrait.
  ExpectMedia({.viewportSize = Vector2d(10.0, 10.0)}, {
                                                          {"(orientation: portrait)",
                                                           Media::Matches},
                                                      });
}

TEST(ConditionParser, HostSettings) {
  ExpectMedia({.settings = {.colorScheme = ColorScheme::Dark, .resolution = 2.0}},
              {
                  {"(prefers-color-scheme: dark)", Media::Matches},
                  {"(prefers-color-scheme: light)", Media::DoesNotMatch},
                  {"(prefers-color-scheme: no-preference)", Media::UnknownDoesNotMatch},
                  {"(resolution: 2dppx)", Media::Matches},
                  {"(resolution: 2x)", Media::Matches},
                  {"(resolution: 192dpi)", Media::Matches},
                  {"(min-resolution: 75dpcm)", Media::Matches},
                  {"(resolution >= 3x)", Media::DoesNotMatch},
                  {"(resolution < infinite)", Media::Matches},
                  {"(resolution: 2px)", Media::UnknownDoesNotMatch},
              });
  ExpectMedia({}, {
                      {"(prefers-color-scheme: light)", Media::Matches},
                      {"(resolution: 1dppx)", Media::Matches},
                      {"(color)", Media::Matches},
                      {"(color: 8)", Media::Matches},
                      {"(min-color: 8.0)", Media::UnknownDoesNotMatch},
                      {"(color-index)", Media::DoesNotMatch},
                      {"(monochrome)", Media::DoesNotMatch},
                      {"(monochrome: 0)", Media::Matches},
                      {"(grid)", Media::DoesNotMatch},
                      {"(grid: 0)", Media::Matches},
                      {"(grid: 2)", Media::UnknownDoesNotMatch},
                      {"(min-grid: 0)", Media::UnknownDoesNotMatch},
                  });
}

/// Supports `good: value` only.
bool SupportsGoodValue(const Declaration& declaration) {
  return declaration.name == "good" && declaration.values.size() == 1 &&
         declaration.values.front().isToken<Token::Ident>() &&
         declaration.values.front().tryGetToken<Token::Ident>()->value == "value";
}

struct SupportsCase {
  std::string_view condition;
  std::optional<bool> expected;
};

TEST(ConditionParser, SupportsConditions) {
  for (const SupportsCase& testCase : std::initializer_list<SupportsCase>{
           {"(good: value)", true},
           {"( good : value )", true},
           {"(good: value !important)", true},
           {"(good: other)", false},
           {"(bad: value)", false},
           {"not (bad: value)", true},
           {"NOT (good: value)", false},
           {"(good: value) and (bad: value)", false},
           {"(bad: value) or (good: value)", true},
           {"((bad: value) or (good: value)) and (not (bad: value))", true},
           // Syntax reserved for future use is false rather than unknown.
           {"(unknown syntax)", false},
           {"not (unknown syntax)", true},
           {"not ()", true},
           {"not future(1)", true},
           {"(good: value; good: value)", false},
           {"", std::nullopt},
           {"good: value", std::nullopt},
           {"(good: value) and", std::nullopt},
           {"(good: value) (good: value)", std::nullopt},
           {"(good: value) and (good: value) or (good: value)", std::nullopt},
           {"not not (good: value)", std::nullopt},
           {"(good: value), (good: value)", std::nullopt},
       }) {
    EXPECT_THAT(
        EvaluateSupportsCondition(ValueParser::Parse(testCase.condition), &SupportsGoodValue),
        Eq(testCase.expected))
        << testCase.condition;
  }
}

TEST(ConditionParser, SupportsSelectorFunction) {
  for (const SupportsCase& testCase : std::initializer_list<SupportsCase>{
           {"selector(rect)", true},
           {"selector(g > rect.a:not(#b))", true},
           {"selector(:nth-child(2n + 1 of rect, circle))", true},
           {"selector(:is(rect, circle))", true},
           // `:is()` drops arguments it does not understand, but they are not supported.
           {"selector(:is(rect, !))", false},
           {"selector(rect, circle)", false},
           {"selector(!)", false},
           {"selector()", false},
           {"not selector(!)", true},
       }) {
    EXPECT_THAT(EvaluateSupportsCondition(ValueParser::Parse(testCase.condition), nullptr),
                Eq(testCase.expected))
        << testCase.condition;
  }
}

TEST(ConditionParser, SupportsWithoutACallbackSupportsNoDeclaration) {
  EXPECT_THAT(EvaluateSupportsCondition(ValueParser::Parse("(good: value)"), nullptr),
              Optional(false));
}

TEST(ConditionParser, ImportSupportsAcceptsABareDeclaration) {
  for (const SupportsCase& testCase : std::initializer_list<SupportsCase>{
           {"good: value", true},
           {"bad: value", false},
           {"not (bad: value)", true},
           {"(good: value) and (good: value)", true},
           {"!", std::nullopt},
           {"", std::nullopt},
       }) {
    EXPECT_THAT(EvaluateImportSupports(ValueParser::Parse(testCase.condition), &SupportsGoodValue),
                Eq(testCase.expected))
        << testCase.condition;
  }
}

}  // namespace
}  // namespace donner::css::parser
