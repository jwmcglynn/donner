#include "donner/svg/components/ConditionalProcessingComponent.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <optional>
#include <vector>

#include "donner/base/RcString.h"

using testing::Eq;
using testing::Not;
using testing::Optional;

namespace donner::svg::components {

namespace {

/**
 * Matches a `systemLanguage` attribute value that evaluates to true against the given
 * user-preferred language, per \ref SystemLanguageMatches.
 */
MATCHER_P(MatchesUserLanguage, userLanguage,
          std::string("systemLanguage value ") + (negation ? "does not match" : "matches") +
              " user language '" + std::string(userLanguage) + "'") {
  return SystemLanguageMatches(arg, userLanguage);
}

/**
 * Matches a \ref ConditionalProcessingComponent whose attributes all evaluate to true, per \ref
 * EvaluateConditionalProcessing.
 */
MATCHER(EvaluatesToTrue, std::string("conditional-processing attributes evaluate to ") +
                             (negation ? "false" : "true")) {
  return EvaluateConditionalProcessing(arg);
}

/// Matches a `requiredExtensions` value that evaluates to true against the declared extensions.
MATCHER_P(IsSupportedBy, supportedExtensions,
          std::string("requiredExtensions value ") + (negation ? "is not" : "is") +
              " supported by the declared extensions") {
  return RequiredExtensionsSupported(arg, supportedExtensions);
}

const std::vector<RcString> kDeclared = NormalizeSupportedExtensions(
    {RcString("https://example.test/b"), RcString("https://example.test/a")});

TEST(RequiredExtensionsSupportedTest, SingleDeclaredTokenPasses) {
  EXPECT_THAT("https://example.test/a", IsSupportedBy(kDeclared));
  EXPECT_THAT("https://example.test/b", IsSupportedBy(kDeclared));
}

TEST(RequiredExtensionsSupportedTest, UnknownTokenFails) {
  EXPECT_THAT("https://example.test/c", Not(IsSupportedBy(kDeclared)));
  EXPECT_THAT("https://example.test/a", Not(IsSupportedBy(std::vector<RcString>{})));
}

TEST(RequiredExtensionsSupportedTest, EveryTokenMustBeDeclared) {
  EXPECT_THAT("https://example.test/a https://example.test/b", IsSupportedBy(kDeclared));
  EXPECT_THAT("https://example.test/a https://example.test/c", Not(IsSupportedBy(kDeclared)));
  EXPECT_THAT("https://example.test/c https://example.test/a", Not(IsSupportedBy(kDeclared)));
}

TEST(RequiredExtensionsSupportedTest, DuplicateTokensPass) {
  EXPECT_THAT("https://example.test/a https://example.test/a", IsSupportedBy(kDeclared));
}

TEST(RequiredExtensionsSupportedTest, AnyAsciiWhitespaceSeparatesTokens) {
  EXPECT_THAT("\t https://example.test/a\n\r https://example.test/b \f", IsSupportedBy(kDeclared));
}

TEST(RequiredExtensionsSupportedTest, BlankValueFails) {
  EXPECT_THAT("", Not(IsSupportedBy(std::vector<RcString>{})));
  EXPECT_THAT(" \t\n ", Not(IsSupportedBy(std::vector<RcString>{})));
  EXPECT_THAT("", Not(IsSupportedBy(kDeclared)));
  EXPECT_THAT(" \t\n\r\f ", Not(IsSupportedBy(kDeclared)));
}

TEST(RequiredExtensionsSupportedTest, ComparesBytesExactly) {
  EXPECT_THAT("HTTPS://example.test/a", Not(IsSupportedBy(kDeclared)));
  EXPECT_THAT("https://example.test/a/", Not(IsSupportedBy(kDeclared)));
  EXPECT_THAT("https://example.test/", Not(IsSupportedBy(kDeclared)));
}

TEST(NormalizeSupportedExtensionsTest, SortsAndDropsDuplicatesAndUnmatchableEntries) {
  EXPECT_THAT(
      NormalizeSupportedExtensions({RcString("b"), RcString(""), RcString("a"), RcString("b"),
                                    RcString("has space"), RcString("tab\there")}),
      testing::ElementsAre(RcString("a"), RcString("b")));
}

/// Matches a \ref ConditionalProcessingComponent that evaluates to true against \p context.
MATCHER_P(EvaluatesToTrueWith, context,
          std::string("conditional-processing attributes evaluate to ") +
              (negation ? "false" : "true") + " with the given languages and extensions") {
  return EvaluateConditionalProcessing(arg, context);
}

TEST(EvaluateConditionalProcessingTest, DeclaredExtensionEvaluatesToTrue) {
  const std::vector<RcString> languages = {RcString("en")};
  const ConditionalProcessingContext context{.userLanguages = languages,
                                             .supportedExtensions = kDeclared};
  ConditionalProcessingComponent conditional;
  conditional.requiredExtensions = "https://example.test/a";
  EXPECT_THAT(conditional, EvaluatesToTrueWith(context));
  EXPECT_THAT(conditional, Not(EvaluatesToTrue()))
      << "Without a declaration, no extension is supported";

  conditional.systemLanguage = "ru";
  EXPECT_THAT(conditional, Not(EvaluatesToTrueWith(context)))
      << "A declared extension does not override a failing systemLanguage";
}

TEST(SystemLanguageMatchesTest, ExactMatch) {
  EXPECT_THAT("en", MatchesUserLanguage("en"));
  EXPECT_THAT("ru", Not(MatchesUserLanguage("en")));
}

TEST(SystemLanguageMatchesTest, SubtagOfUserLanguageMatches) {
  // A document tag more specific than the user language still matches ("en-GB" matches user
  // language "en"), following resvg's evaluation of the resvg-test-suite goldens.
  EXPECT_THAT("en-GB", MatchesUserLanguage("en"));
  EXPECT_THAT("en-US", MatchesUserLanguage("en"));
  EXPECT_THAT("ru-RU", Not(MatchesUserLanguage("en")));
}

TEST(SystemLanguageMatchesTest, PrefixWithoutSubtagSeparatorDoesNotMatch) {
  // "eng" shares the prefix "en" but is a different language tag.
  EXPECT_THAT("eng", Not(MatchesUserLanguage("en")));
}

TEST(SystemLanguageMatchesTest, CommaSeparatedListMatchesAnyTag) {
  EXPECT_THAT("ru, en", MatchesUserLanguage("en"));
  EXPECT_THAT("ru,en-GB", MatchesUserLanguage("en"));
  EXPECT_THAT("ru, fr", Not(MatchesUserLanguage("en")));
}

TEST(SystemLanguageMatchesTest, MatchIsCaseInsensitive) {
  EXPECT_THAT("EN", MatchesUserLanguage("en"));
  EXPECT_THAT("En-gb", MatchesUserLanguage("en"));
}

TEST(SystemLanguageMatchesTest, EmptyValueDoesNotMatch) {
  EXPECT_THAT("", Not(MatchesUserLanguage("en")));
  EXPECT_THAT("  ", Not(MatchesUserLanguage("en")));
  EXPECT_THAT(",,", Not(MatchesUserLanguage("en")));
}

TEST(SystemLanguageMatchRankTest, ReturnsHighestPriorityMatchIndex) {
  const std::vector<RcString> userLanguages = {RcString("fr"), RcString("en")};
  EXPECT_THAT(SystemLanguageMatchRank("en", userLanguages), Optional(1));
  EXPECT_THAT(SystemLanguageMatchRank("fr", userLanguages), Optional(0));
  EXPECT_THAT(SystemLanguageMatchRank("en, fr", userLanguages), Optional(0));
}

TEST(SystemLanguageMatchRankTest, NoMatchReturnsNullopt) {
  const std::vector<RcString> userLanguages = {RcString("fr"), RcString("en")};
  EXPECT_THAT(SystemLanguageMatchRank("ru", userLanguages), Eq(std::nullopt));
  EXPECT_THAT(SystemLanguageMatchRank("", userLanguages), Eq(std::nullopt));
  EXPECT_THAT(SystemLanguageMatchRank("fr", {}), Eq(std::nullopt));
}

TEST(SystemLanguageMatchRankTest, SubtagAndCaseRulesMatchSystemLanguageMatches) {
  const std::vector<RcString> userLanguages = {RcString("fr"), RcString("en")};
  EXPECT_THAT(SystemLanguageMatchRank("EN-GB", userLanguages), Optional(1));
  EXPECT_THAT(SystemLanguageMatchRank("eng", userLanguages), Eq(std::nullopt));
}

/// Matches a \ref ConditionalProcessingComponent whose non-language attributes pass with no
/// declared extensions.
MATCHER(NonLanguagePasses, std::string("non-language conditional-processing attributes ") +
                               (negation ? "fail" : "pass")) {
  return NonLanguageConditionalProcessingPasses(arg, {});
}

TEST(NonLanguageConditionalProcessingPassesTest, IgnoresSystemLanguage) {
  ConditionalProcessingComponent conditional;
  conditional.systemLanguage = "ru-RU";
  EXPECT_THAT(conditional, NonLanguagePasses());

  conditional.requiredExtensions = "http://example.org/bogus";
  EXPECT_THAT(conditional, Not(NonLanguagePasses()));
}

TEST(EvaluateConditionalProcessingTest, NoAttributesEvaluatesToTrue) {
  EXPECT_THAT(ConditionalProcessingComponent{}, EvaluatesToTrue());
}

TEST(EvaluateConditionalProcessingTest, RequiredFeaturesIsIgnored) {
  // requiredFeatures is deprecated in SVG2 and always evaluates to true, matching resvg
  // (structure/switch/requiredFeatures.svg renders the child which declares a feature string).
  ConditionalProcessingComponent conditional;
  conditional.requiredFeatures = "http://www.w3.org/TR/SVG11/feature#Structure";
  EXPECT_THAT(conditional, EvaluatesToTrue());

  conditional.requiredFeatures = "http://example.org/bogus";
  EXPECT_THAT(conditional, EvaluatesToTrue());
}

TEST(EvaluateConditionalProcessingTest, NonEmptyRequiredExtensionsEvaluatesToFalse) {
  ConditionalProcessingComponent conditional;
  conditional.requiredExtensions = "http://example.org/bogus";
  EXPECT_THAT(conditional, Not(EvaluatesToTrue()));
}

TEST(EvaluateConditionalProcessingTest, EmptyRequiredExtensionsEvaluatesToFalse) {
  // Per SVG 2 section 5.6.4, a present but empty or whitespace-only requiredExtensions evaluates to
  // false, while an absent attribute evaluates to true.
  const std::vector<RcString> languages = {RcString("en")};
  const ConditionalProcessingContext context{.userLanguages = languages,
                                             .supportedExtensions = kDeclared};

  ConditionalProcessingComponent conditional;
  EXPECT_THAT(conditional, EvaluatesToTrue());
  EXPECT_THAT(conditional, EvaluatesToTrueWith(context));

  conditional.requiredExtensions = "";
  EXPECT_THAT(conditional, Not(EvaluatesToTrue()));
  EXPECT_THAT(conditional, Not(EvaluatesToTrueWith(context)));

  conditional.requiredExtensions = "  ";
  EXPECT_THAT(conditional, Not(EvaluatesToTrue()));
  EXPECT_THAT(conditional, Not(EvaluatesToTrueWith(context)));

  conditional.requiredExtensions = "\t\n\r ";
  EXPECT_THAT(conditional, Not(EvaluatesToTrue()));
  EXPECT_THAT(conditional, Not(EvaluatesToTrueWith(context)));

  conditional.requiredExtensions = std::nullopt;
  EXPECT_THAT(conditional, EvaluatesToTrue());
  EXPECT_THAT(conditional, EvaluatesToTrueWith(context));
}

TEST(EvaluateConditionalProcessingTest, SystemLanguageEvaluatedAgainstUserLanguage) {
  ConditionalProcessingComponent conditional;
  conditional.systemLanguage = "en-GB";
  EXPECT_THAT(conditional, EvaluatesToTrue());

  conditional.systemLanguage = "ru-RU";
  EXPECT_THAT(conditional, Not(EvaluatesToTrue()));

  conditional.systemLanguage = "";
  EXPECT_THAT(conditional, Not(EvaluatesToTrue()));
}

TEST(EvaluateConditionalProcessingTest, AllPresentAttributesMustEvaluateToTrue) {
  ConditionalProcessingComponent conditional;
  conditional.systemLanguage = "en";
  conditional.requiredExtensions = "http://example.org/bogus";
  EXPECT_THAT(conditional, Not(EvaluatesToTrue()));

  conditional.requiredExtensions = "";
  EXPECT_THAT(conditional, Not(EvaluatesToTrue()));

  conditional.requiredExtensions = std::nullopt;
  EXPECT_THAT(conditional, EvaluatesToTrue());
}

TEST(SplitConditionalProcessingTest, SplitsLikeTheEvaluation) {
  EXPECT_THAT(SplitRequiredExtensions(""), testing::IsEmpty());
  EXPECT_THAT(SplitRequiredExtensions(" \t\n"), testing::IsEmpty());
  EXPECT_THAT(SplitRequiredExtensions("a,b  c\n"), testing::ElementsAre("a,b", "c"));

  EXPECT_THAT(SplitSystemLanguage(""), testing::IsEmpty());
  EXPECT_THAT(SplitSystemLanguage(" , ,"), testing::IsEmpty());
  EXPECT_THAT(SplitSystemLanguage("en , de-AT,,fr"), testing::ElementsAre("en", "de-AT", "fr"));
}

}  // namespace

}  // namespace donner::svg::components
