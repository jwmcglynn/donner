#include "donner/css/Selector.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <array>
#include <limits>
#include <map>
#include <span>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

#include "donner/base/RcString.h"
#include "donner/base/element/tests/FakeElement.h"
#include "donner/base/tests/ParseResultTestUtils.h"
#include "donner/base/xml/XMLQualifiedName.h"
#include "donner/css/Specificity.h"
#include "donner/css/details/AnbValue.h"
#include "donner/css/parser/SelectorParser.h"
#include "donner/css/tests/SelectorTestUtils.h"

using testing::ElementsAre;
using testing::ElementsAreArray;

namespace donner::css::parser {

using xml::XMLQualifiedName;
using xml::XMLQualifiedNameRef;

class SelectorTests : public testing::Test {
protected:
  bool matches(std::string_view selector, const FakeElement& element) {
    auto maybeSelector = SelectorParser::Parse(selector);
    EXPECT_THAT(maybeSelector, NoParseError());
    if (maybeSelector.hasError()) {
      return false;
    }

    return maybeSelector.result().matches(element).matched;
  }

  bool dependsOnPseudoTreePosition(std::string_view name) {
    CompoundSelector compound;
    compound.entries.emplace_back(PseudoClassSelector(RcString(name)));
    ComplexSelector complex;
    complex.entries.push_back({Combinator::Descendant, std::move(compound)});
    Selector selector;
    selector.entries.push_back(std::move(complex));
    return selector.dependsOnTreePosition();
  }

  bool dependsOnTreePosition(std::string_view selector) {
    auto maybeSelector = SelectorParser::Parse(selector);
    EXPECT_THAT(maybeSelector, NoParseError());
    if (maybeSelector.hasError()) {
      return false;
    }

    return maybeSelector.result().dependsOnTreePosition();
  }

  bool dependsOnTextContent(std::string_view selector) {
    auto maybeSelector = SelectorParser::Parse(selector);
    EXPECT_THAT(maybeSelector, NoParseError());
    if (maybeSelector.hasError()) {
      return false;
    }

    return maybeSelector.result().dependsOnTextContent();
  }

  bool doesNotMatch(std::string_view selector, const FakeElement& element) {
    auto maybeSelector = SelectorParser::Parse(selector);
    EXPECT_THAT(maybeSelector, NoParseError());
    if (maybeSelector.hasError()) {
      return false;
    }

    return !maybeSelector.result().matches(element).matched;
  }
};

TEST_F(SelectorTests, LongChainBacktracksAcrossANearerMatchingAncestor) {
  FakeElement root("root");
  FakeElement outer("a");
  FakeElement inner("a");
  FakeElement parent("b");
  FakeElement leaf("c");
  root.appendChild(outer);
  outer.appendChild(inner);
  inner.appendChild(parent);
  parent.appendChild(leaf);

  auto parsed = SelectorParser::Parse("root > a b > c");
  ASSERT_THAT(parsed, NoParseError());
  // 6 candidate visits plus 1 compound-entry check per visit.
  SelectorTraversalBudget budget(12);
  SelectorMatchOptions<FakeElement> options;
  options.traversalBudget = &budget;
  EXPECT_THAT(parsed.result().matches(leaf, options).matched, testing::IsTrue());
  EXPECT_EQ(budget.steps(), 12u);

  SelectorTraversalBudget limited(11);
  options.traversalBudget = &limited;
  EXPECT_THAT(parsed.result().matches(leaf, options).matched, testing::IsFalse());
  EXPECT_THAT(limited.rejected(), testing::IsTrue());
  EXPECT_EQ(limited.steps(), 11u);
}

TEST_F(SelectorTests, HasRelativeSiblingArguments) {
  FakeElement parent("parent");
  FakeElement anchor("anchor");
  FakeElement a("a");
  FakeElement b("b");
  FakeElement inner("inner");
  FakeElement leaf("leaf");
  parent.appendChild(anchor);
  parent.appendChild(a);
  parent.appendChild(b);
  a.appendChild(inner);
  inner.appendChild(leaf);

  for (const char* selector :
       {":has(+ a)", ":has(~ b)", ":has(+ a inner)", ":has(+ a > inner > leaf)", ":has(+ a + b)",
        ":has(+ a:is(a))", ":has(+ :where(a))"}) {
    SCOPED_TRACE(selector);
    EXPECT_TRUE(matches(selector, anchor));
  }
  EXPECT_FALSE(matches(":has(+ b)", anchor));
  EXPECT_FALSE(matches(":has(+ a > leaf)", anchor));
  EXPECT_FALSE(matches(":has(~ anchor)", b));
}

TEST_F(SelectorTests, HasAnchorsTheLeadingCompound) {
  FakeElement root("root");
  FakeElement branch("branch");
  FakeElement a("a");
  FakeElement nestedA("a");
  FakeElement b("b");
  root.appendChild(branch);
  branch.appendChild(a);
  a.appendChild(nestedA);
  nestedA.appendChild(b);

  EXPECT_FALSE(matches(":has(> a b)", root));
  EXPECT_TRUE(matches(":has(> a b)", branch));
  EXPECT_TRUE(matches(":has(a > b)", root));
  EXPECT_TRUE(matches(":has(> branch a > b)", root));
}

TEST_F(SelectorTests, SupportedPseudoClassesSurviveForgivingLists) {
  FakeElement root("root");
  FakeElement a("a");
  root.appendChild(a);
  for (const char* selector :
       {":is(:not(.missing))", ":where(:defined)", ":is(:has(> a))", ":has(> :is(a))",
        ":has(> :where(a))", ":has(:is(:has(a), a))", ":has(:is(::before, a))"}) {
    SCOPED_TRACE(selector);
    EXPECT_TRUE(matches(selector, root));
  }
  EXPECT_TRUE(matches(":nth-child(1 of :is(a))", a));
  EXPECT_TRUE(matches(":is(.missing, :root)", root));
  EXPECT_FALSE(matches(":is(:not(:unsupported))", root));
}

TEST_F(SelectorTests, HasSiblingTraversalSharesTheWorkBudget) {
  FakeElement parent("parent");
  FakeElement a("a");
  FakeElement b("b");
  parent.appendChild(a);
  parent.appendChild(b);
  auto parsed = SelectorParser::Parse(":has(~ b)");
  ASSERT_THAT(parsed, NoParseError());
  SelectorTraversalBudget budget(1);
  SelectorMatchOptions<FakeElement> options;
  options.traversalBudget = &budget;
  EXPECT_FALSE(parsed.result().matches(a, options).matched);
  EXPECT_TRUE(budget.rejected());
  EXPECT_EQ(budget.steps(), 1u);
}

TEST_F(SelectorTests, NthChildChargesTheElementAndEachPrecedingSiblingTwice) {
  // Derived before running: one step for the candidate, one for the compound entry, one for the
  // element, then for each sibling walked one navigation step and one visit, and one navigation
  // step that ends the walk, so the element at position p costs 2p + 2 steps.
  FakeElement parent("parent");
  FakeElement first("a");
  FakeElement second("a");
  FakeElement third("a");
  parent.appendChild(first);
  parent.appendChild(second);
  parent.appendChild(third);
  const auto run = [&](std::string_view selector, std::size_t limit) {
    auto parsed = SelectorParser::Parse(selector);
    EXPECT_THAT(parsed, NoParseError());
    SelectorTraversalBudget budget(limit);
    SelectorMatchOptions<FakeElement> options;
    options.traversalBudget = &budget;
    const bool matched = parsed.result().matches(third, options).matched;
    return std::make_tuple(matched, budget.steps(), budget.rejected());
  };

  EXPECT_THAT(run(":nth-child(3)", 100), testing::FieldsAre(true, std::size_t{8}, false));
  EXPECT_THAT(run(":nth-child(1)", 100), testing::FieldsAre(false, std::size_t{8}, false));
  EXPECT_THAT(run(":nth-of-type(3)", 100), testing::FieldsAre(true, std::size_t{8}, false));
  // From the end the third child is first: candidate, compound entry, element, and walk's end.
  EXPECT_THAT(run(":nth-last-child(1)", 100), testing::FieldsAre(true, std::size_t{4}, false));
  // Seven steps are one short: the walk stops and the match is rejected, not counted as a match.
  EXPECT_THAT(run(":nth-child(3)", 7), testing::FieldsAre(false, std::size_t{7}, true));
  // An element outside the `of S` filter is not walked: outer candidate + compound entry,
  // element, and the filter's own candidate + compound entry.
  EXPECT_THAT(run(":nth-child(1 of .x)", 100), testing::FieldsAre(false, std::size_t{5}, false));
}

TEST_F(SelectorTests, ClassAndIncludesUseCssWhitespace) {
  FakeElement element("g");
  for (const char separator : {' ', '\t', '\n', '\r', '\f'}) {
    SCOPED_TRACE(static_cast<int>(separator));
    const std::string tokens = std::string("first") + separator + "second";
    element.setClassName(RcString(tokens));
    element.setAttribute("tokens", RcString(tokens));
    EXPECT_TRUE(matches(".second", element));
    EXPECT_TRUE(matches("[tokens~=second]", element));
    EXPECT_TRUE(matches("[tokens~=SECOND i]", element));
  }
  element.setClassName("first\vsecond");
  element.setAttribute("tokens", "first\vsecond");
  EXPECT_FALSE(matches(".second", element));
  EXPECT_FALSE(matches("[tokens~=second]", element));
  element.setAttribute("tokens", "");
  EXPECT_FALSE(matches("[tokens~='']", element));
}

TEST_F(SelectorTests, ForgivingScopeFunctionsKeepAncestorContext) {
  FakeElement root("root");
  FakeElement mid("mid");
  root.appendChild(mid);
  SelectorMatchOptions<FakeElement> options;
  options.scopeElement = &root;
  for (const char* input : {":scope > mid", ":is(:scope) > mid", ":where(:scope) > mid"}) {
    SCOPED_TRACE(input);
    auto selector = SelectorParser::Parse(input);
    ASSERT_THAT(selector, NoParseError());
    EXPECT_TRUE(selector.result().matches(mid, options).matched);
  }
  auto nth = SelectorParser::Parse(":nth-child(1 of :scope)");
  ASSERT_THAT(nth, NoParseError());
  options.scopeElement = &mid;
  EXPECT_TRUE(nth.result().matches(mid, options).matched);
}

TEST_F(SelectorTests, TypeMatch) {
  FakeElement root("rect");
  FakeElement child1("a");
  FakeElement child2("elm");
  FakeElement child3(XMLQualifiedNameRef("my-namespace", "elm"));

  root.appendChild(child1);

  SCOPED_TRACE(testing::Message() << "*** Tree structure:\n" << root.printAsTree() << "\n");

  EXPECT_TRUE(matches("rect", root));
  EXPECT_TRUE(matches("a", child1));
  EXPECT_FALSE(matches("rect", child1));

  EXPECT_TRUE(matches("*", root));
  EXPECT_TRUE(matches("*", child1));

  // Namespace matching.
  EXPECT_TRUE(matches("|a", child1));
  EXPECT_FALSE(matches("|a", child2));

  EXPECT_TRUE(matches("|elm", child2));
  EXPECT_FALSE(matches("my-namespace|elm", child2));

  EXPECT_FALSE(matches("|elm", child3));
  EXPECT_TRUE(matches("my-namespace|elm", child3));

  // Wildcards match both.
  EXPECT_TRUE(matches("*|elm", child2));
  EXPECT_TRUE(matches("*|elm", child3));
}

TEST_F(SelectorTests, Combinators) {
  FakeElement root("root");
  FakeElement mid("mid");
  FakeElement childA("a");
  FakeElement childB("b");
  FakeElement childC("c");
  FakeElement childD("d");

  root.appendChild(mid);
  mid.appendChild(childA);
  mid.appendChild(childB);
  mid.appendChild(childC);
  mid.appendChild(childD);

  SCOPED_TRACE(testing::Message() << "*** Tree structure:\n" << root.printAsTree() << "\n");

  EXPECT_TRUE(matches("root a", childA));
  EXPECT_FALSE(matches("root > a", childA));
  EXPECT_TRUE(matches("root > mid", mid));
  EXPECT_TRUE(matches("a + b", childB));
  EXPECT_FALSE(matches("a + c", childC));
  EXPECT_TRUE(matches("a ~ c", childC));
  EXPECT_TRUE(matches("b ~ c", childC));
  EXPECT_TRUE(matches("root > mid a + b ~ d", childD));
  EXPECT_FALSE(matches("root > mid a + b ~ d", childC));
}

TEST_F(SelectorTests, AttributeMatch) {
  FakeElement root("rect");
  FakeElement child1("a");

  root.appendChild(child1);
  root.setAttribute(XMLQualifiedName("attr"), "value");
  child1.setAttribute(XMLQualifiedName("my-namespace", "attr"), "value2");
  root.setAttribute(XMLQualifiedName("list"), "abc def a");
  child1.setAttribute(XMLQualifiedName("list"), "ABC DEF A");
  root.setAttribute(XMLQualifiedName("dash"), "one-two-three");
  child1.setAttribute(XMLQualifiedName("dash"), "ONE-two-THree");
  root.setAttribute(XMLQualifiedName("long"), "the quick brown fox");
  child1.setAttribute(XMLQualifiedName("long"), "THE QUICK BROWN FOX");

  // Use the same attribute name with different namespaces on root.
  root.setAttribute(XMLQualifiedName("dupe"), "value1");
  root.setAttribute(XMLQualifiedName("my-namespace", "dupe"), "value2");

  SCOPED_TRACE(testing::Message() << "*** Tree structure:\n" << root.printAsTree() << "\n");

  // No matcher: Matches if the attribute exists.
  EXPECT_TRUE(matches("[attr]", root));
  EXPECT_FALSE(matches("[attr]", child1));
  EXPECT_FALSE(matches("[doesNotExist]", root));

  // Attribute namespaces
  EXPECT_TRUE(matches("[*|attr]", root));
  EXPECT_TRUE(matches("[*|attr]", child1));
  EXPECT_TRUE(doesNotMatch("[*|none]", child1));

  EXPECT_TRUE(matches("[|attr]", root));
  EXPECT_TRUE(doesNotMatch("[|attr]", child1));
  EXPECT_TRUE(doesNotMatch("[my-namespace|attr]", root));
  EXPECT_TRUE(matches("[my-namespace|attr]", child1));

  EXPECT_TRUE(doesNotMatch("[*|attr=invalid]", root));
  EXPECT_TRUE(doesNotMatch("[*|attr=invalid]", child1));

  // Attribute namespaces will match values from both attributes
  EXPECT_TRUE(matches("[*|attr ^= value]", root));
  EXPECT_TRUE(matches("[*|attr ^= value]", child1));
  EXPECT_TRUE(matches("[*|dupe = value1]", root));
  EXPECT_TRUE(matches("[*|dupe = value2]", root));

  // Includes [attr ~= str]: Matches if the attribute is a space-separated list of strings and one
  // of them exactly matches.
  EXPECT_TRUE(matches("[list~=abc]", root));
  EXPECT_TRUE(matches("[list~=\"abc\"]", root));
  EXPECT_FALSE(matches("[list~=ABC]", root));
  EXPECT_TRUE(matches("[list~=def]", root));
  EXPECT_TRUE(matches("[list~=a]", root));
  EXPECT_FALSE(matches("[list~=b]", root));

  // Includes [attr ~= str i] (case-insensitive).
  EXPECT_TRUE(matches("[list~=abc i]", root));
  EXPECT_TRUE(matches("[list~=\"abc\" i]", root));
  EXPECT_TRUE(matches("[list~=abc i]", child1));
  EXPECT_TRUE(matches("[list~=ABC i]", root));
  EXPECT_TRUE(matches("[list~=ABC i]", child1));

  // DashMatch [attr |= str]: Matches if the attribute exactly matches or matches the start of the
  // value plus a hyphen.
  EXPECT_TRUE(matches("[dash|=one]", root));
  EXPECT_TRUE(matches("[dash|=one-two]", root));
  EXPECT_TRUE(matches("[dash|=one-two-three]", root));
  EXPECT_TRUE(matches("[dash|=\"one-two-three\"]", root));
  EXPECT_FALSE(matches("[dash|=one-]", root));
  EXPECT_FALSE(matches("[dash|=invalid]", root));

  // DashMatch [attr |= str i] (case-insensitive).
  EXPECT_TRUE(matches("[dash|=one i]", root));
  EXPECT_TRUE(matches("[dash|=ONE i]", root));
  EXPECT_TRUE(matches("[dash|=\"ONE\" i]", root));
  EXPECT_TRUE(matches("[dash|=one i]", child1));
  EXPECT_TRUE(matches("[dash|=ONE i]", child1));
  EXPECT_TRUE(matches("[dash|=\"ONE\" i]", child1));

  EXPECT_TRUE(matches("[dash|=one-two-three i]", root));
  EXPECT_TRUE(matches("[dash|=one-two-three i]", child1));
  EXPECT_FALSE(matches("[dash|=INVALID i]", root));

  // PrefixMatch [attr ^= str]: Matches if the attribute starts with the given string.
  EXPECT_TRUE(matches("[long^=the]", root));
  EXPECT_TRUE(matches("[long^=\"the \"]", root));
  EXPECT_TRUE(matches("[long$=\"the quick brown fox\"]", root));
  EXPECT_TRUE(matches("[long^=\"the qui\"]", root));
  EXPECT_FALSE(matches("[long^=\"the long\"]", root));

  // PrefixMatch [attr ^= str i] (case-insensitive).
  EXPECT_TRUE(matches("[long^=THE i]", root));
  EXPECT_TRUE(matches("[long^=the i]", child1));
  EXPECT_TRUE(matches("[long^=\"THE \" i]", root));
  EXPECT_TRUE(matches("[long^=\"the \" i]", child1));
  EXPECT_TRUE(matches("[long^=\"the qui\" i]", child1));
  EXPECT_FALSE(matches("[long^=\"the long\" i]", child1));

  // SuffixMatch [attr $= str]: Matches if the attribute ends with the given string.
  EXPECT_TRUE(matches("[long$=fox]", root));
  EXPECT_TRUE(matches("[long$=\" fox\"]", root));
  EXPECT_TRUE(matches("[long$=\"brown fox\"]", root));
  EXPECT_TRUE(matches("[long$=\"the quick brown fox\"]", root));
  EXPECT_FALSE(matches("[long$=\"foxes\"]", root));

  // SuffixMatch [attr $= str i] (case-insensitive).
  EXPECT_TRUE(matches("[long$=FOX i]", root));
  EXPECT_TRUE(matches("[long$=fox i]", child1));
  EXPECT_TRUE(matches("[long$=\" FOX\" i]", root));
  EXPECT_TRUE(matches("[long$=\" fox\" i]", child1));
  EXPECT_TRUE(matches("[long$=\"brown fox\" i]", child1));
  EXPECT_TRUE(matches("[long$=\"the quick brown fox\" i]", child1));
  EXPECT_FALSE(matches("[long$=\"foxes\" i]", child1));

  // SubstringMatch [attr *= str]: Matches if the attribute contains the given string.
  EXPECT_TRUE(matches("[long*=brown]", root));
  EXPECT_TRUE(matches("[long*=\"brown\"]", root));
  EXPECT_TRUE(matches("[long*=\"quick brown fox\"]", root));
  EXPECT_TRUE(matches("[long*=\"the quick brown fox\"]", root));
  EXPECT_FALSE(matches("[long*=\"the quick brown foxes\"]", root));

  // SubstringMatch [attr *= str i] (case-insensitive).
  EXPECT_TRUE(matches("[long*=BROWN i]", root));
  EXPECT_TRUE(matches("[long*=brown i]", child1));
  EXPECT_TRUE(matches("[long*=\"FOX\" i]", root));
  EXPECT_TRUE(matches("[long*=\"fox\" i]", child1));
  EXPECT_TRUE(matches("[long*=\"quick brown fox\" i]", child1));
  EXPECT_TRUE(matches("[long*=\"the quick brown fox\" i]", child1));
  EXPECT_FALSE(matches("[long*=\"the quick brown foxes\" i]", child1));

  // Eq [attr = str]: Matches if the attribute exactly matches the given string.
  EXPECT_TRUE(matches("[attr=value]", root));
  EXPECT_FALSE(matches("[attr=invalid]", root));
  EXPECT_TRUE(matches("[list=\"abc def a\"]", root));
  EXPECT_FALSE(matches("[list=\"abc def a\"]", child1));
  EXPECT_TRUE(matches("[list=\"ABC DEF A\"]", child1));
  EXPECT_TRUE(matches("[dash=one-two-three]", root));
  EXPECT_TRUE(matches("[dash=ONE-two-THree]", child1));
  EXPECT_FALSE(matches("[dash=INVALID]", root));
  EXPECT_TRUE(matches("[long=\"the quick brown fox\"]", root));
  EXPECT_FALSE(matches("[long=\"the quick brown\"]", root));

  // Eq [attr = str i] (case-insensitive).
  EXPECT_TRUE(matches("[attr=VALUE i]", root));
  EXPECT_FALSE(matches("[attr=INVALID i]", root));
  EXPECT_TRUE(matches("[list=\"ABC DEF A\" i]", root));
  EXPECT_TRUE(matches("[list=\"abc def a\" i]", child1));
  EXPECT_TRUE(matches("[dash=one-two-three i]", root));
  EXPECT_TRUE(matches("[dash=one-two-three i]", child1));
  EXPECT_FALSE(matches("[dash=INVALID i]", root));
  EXPECT_TRUE(matches("[long=\"THE QUICK BROWN FOX\" i]", root));
  EXPECT_FALSE(matches("[long=\"THE QUICK BROWN\" i]", root));
}

TEST_F(SelectorTests, EmptySubstringPrefixAndSuffixAttributeSelectorsNeverMatch) {
  FakeElement nonEmpty("rect");
  nonEmpty.setAttribute(XMLQualifiedName("a"), "x");
  nonEmpty.setAttribute(XMLQualifiedName("ns", "a"), "x");

  FakeElement emptyVal("rect");
  emptyVal.setAttribute(XMLQualifiedName("a"), "");
  emptyVal.setAttribute(XMLQualifiedName("ns", "a"), "");

  FakeElement spaced("rect");
  spaced.setAttribute(XMLQualifiedName("a"), "x y");
  spaced.setAttribute(XMLQualifiedName("ns", "a"), " ");

  FakeElement absent("rect");
  absent.setAttribute(XMLQualifiedName("other"), "x");

  const std::array<std::pair<std::string_view, const FakeElement*>, 4> candidates = {{
      {"nonEmpty", &nonEmpty},
      {"emptyVal", &emptyVal},
      {"spaced", &spaced},
      {"absent", &absent},
  }};

  const auto matchingLabels = [&](std::string_view selector) -> std::vector<std::string_view> {
    auto parsed = SelectorParser::Parse(selector);
    EXPECT_THAT(parsed, NoParseError()) << selector;
    if (parsed.hasError()) {
      return {"<parse-error>"};
    }
    std::vector<std::string_view> hits;
    for (const auto& [label, element] : candidates) {
      if (parsed.result().matches(*element).matched) {
        hits.push_back(label);
      }
    }
    return hits;
  };

  // Selectors Level 4 section 6.3.2: for [att^=val], [att$=val], and [att*=val], if val is the
  // empty string then the selector does not represent anything.
  for (const std::string_view selector : {
           "[a*=\"\"]",      "[a^=\"\"]",      "[a$=\"\"]",      "[a*='']",      "[a^='']",
           "[a$='']",        "[a*=\"\" i]",    "[a^=\"\" i]",    "[a$=\"\" i]",  "[a*=\"\" I]",
           "[a^=\"\" I]",    "[a$=\"\" I]",    "[a*=\"\" s]",    "[a^=\"\" s]",  "[a$=\"\" s]",
           "[|a*=\"\"]",     "[|a^=\"\"]",     "[|a$=\"\"]",     "[|a*=\"\" i]", "[|a^=\"\" i]",
           "[|a$=\"\" i]",   "[*|a*=\"\"]",    "[*|a^=\"\"]",    "[*|a$=\"\"]",  "[*|a*=\"\" i]",
           "[*|a^=\"\" i]",  "[*|a$=\"\" i]",  "[ns|a*=\"\"]",   "[ns|a^=\"\"]", "[ns|a$=\"\"]",
           "[ns|a*=\"\" i]", "[ns|a^=\"\" i]", "[ns|a$=\"\" i]",
       }) {
    SCOPED_TRACE(selector);
    EXPECT_THAT(matchingLabels(selector), testing::IsEmpty());
  }

  // Selectors Level 4 section 6.3.1: for [att~=val], an empty string or whitespace-containing
  // value never represents anything.
  for (const std::string_view selector : {
           "[a~=\"\"]",
           "[a~=\"\" i]",
           "[a~=\"\" s]",
           "[a~=\" \"]",
           "[a~=\"x y\"]",
           "[*|a~=\"\"]",
           "[ns|a~=\"\"]",
           "[ns|a~=\" \"]",
       }) {
    SCOPED_TRACE(selector);
    EXPECT_THAT(matchingLabels(selector), testing::IsEmpty());
  }

  // Negating never-matching empty substring/prefix/suffix selectors matches every element.
  for (const std::string_view selector : {
           ":not([a*=\"\"])",
           ":not([a^=\"\"])",
           ":not([a$=\"\"])",
           ":not([*|a*=\"\" i])",
       }) {
    SCOPED_TRACE(selector);
    EXPECT_THAT(matchingLabels(selector), ElementsAre("nonEmpty", "emptyVal", "spaced", "absent"));
  }

  // Positive controls: presence and exact empty-string matchers continue to match as specified.
  EXPECT_THAT(matchingLabels("[a]"), ElementsAre("nonEmpty", "emptyVal", "spaced"));
  EXPECT_THAT(matchingLabels("[|a]"), ElementsAre("nonEmpty", "emptyVal", "spaced"));
  EXPECT_THAT(matchingLabels("[*|a]"), ElementsAre("nonEmpty", "emptyVal", "spaced"));
  EXPECT_THAT(matchingLabels("[ns|a]"), ElementsAre("nonEmpty", "emptyVal", "spaced"));

  EXPECT_THAT(matchingLabels("[a=\"\"]"), ElementsAre("emptyVal"));
  EXPECT_THAT(matchingLabels("[a=\"\" i]"), ElementsAre("emptyVal"));
  EXPECT_THAT(matchingLabels("[a=\"\" s]"), ElementsAre("emptyVal"));
  EXPECT_THAT(matchingLabels("[|a=\"\"]"), ElementsAre("emptyVal"));
  EXPECT_THAT(matchingLabels("[*|a=\"\"]"), ElementsAre("emptyVal"));
  EXPECT_THAT(matchingLabels("[ns|a=\"\"]"), ElementsAre("emptyVal"));
  EXPECT_THAT(matchingLabels("[ns|a=\"\" i]"), ElementsAre("emptyVal"));

  EXPECT_THAT(matchingLabels("[a=\"x\"]"), ElementsAre("nonEmpty"));
  EXPECT_THAT(matchingLabels("[a=\"X\" i]"), ElementsAre("nonEmpty"));
  EXPECT_THAT(matchingLabels("[a*=\"x\"]"), ElementsAre("nonEmpty", "spaced"));
  EXPECT_THAT(matchingLabels("[a^=\"x\"]"), ElementsAre("nonEmpty", "spaced"));
  EXPECT_THAT(matchingLabels("[a$=\"x\"]"), ElementsAre("nonEmpty"));
}

TEST_F(SelectorTests, PseudoClassSelectorSimple) {
  // <root>
  // -> midA = <mid>
  //   -> childA = <a>
  //   -> childB = <b>
  //   -> childC = <c>
  // -> midB = <mid>
  //  -> childD = <d>
  // -> midUnknown = <unknown>
  FakeElement root("root");
  FakeElement midA("mid");
  FakeElement midB("mid");
  FakeElement midUnknown("unknown");
  FakeElement childA("a");
  FakeElement childB("b");
  FakeElement childC("c");
  FakeElement childD("d");

  root.appendChild(midA);
  root.appendChild(midB);
  root.appendChild(midUnknown);
  midA.appendChild(childA);
  midA.appendChild(childB);
  midA.appendChild(childC);
  midB.appendChild(childD);

  SCOPED_TRACE(testing::Message() << "*** Tree structure:\n" << root.printAsTree() << "\n");

  // :root
  EXPECT_TRUE(matches(":root", root));
  EXPECT_TRUE(doesNotMatch(":root", midA));
  EXPECT_TRUE(matches(":root > mid", midA));
  EXPECT_TRUE(matches(":root > mid", midB));
  EXPECT_TRUE(doesNotMatch(":root > a", childA));

  // :empty
  EXPECT_TRUE(doesNotMatch(":empty", root));
  EXPECT_TRUE(matches(":empty", childA));

  // :first-child
  EXPECT_TRUE(matches(":first-child", root));
  EXPECT_TRUE(matches(":first-child", midA));
  EXPECT_TRUE(doesNotMatch(":first-child", midB));
  EXPECT_TRUE(matches(":first-child", childA));

  // :last-child
  EXPECT_TRUE(matches(":last-child", root));
  EXPECT_TRUE(doesNotMatch(":last-child", midA));
  EXPECT_TRUE(matches(":last-child", midUnknown));
  EXPECT_TRUE(doesNotMatch(":last-child", childA));
  EXPECT_TRUE(matches(":last-child", childC));
  EXPECT_TRUE(matches(":last-child", childD));

  // :only-child
  EXPECT_TRUE(matches(":only-child", root));
  EXPECT_TRUE(doesNotMatch(":only-child", midA));
  EXPECT_TRUE(doesNotMatch(":only-child", midB));
  EXPECT_TRUE(doesNotMatch(":only-child", childA));
  EXPECT_TRUE(matches(":only-child", childD));

  // :scope
  // See https://www.w3.org/TR/2022/WD-selectors-4-20221111/#the-scope-pseudo for `:scope` rules.
  EXPECT_TRUE(doesNotMatch(":scope", root))
      << ":scope cannot match the element directly, it cannot be the subject of the selector";
  EXPECT_TRUE(doesNotMatch(":scope > root", root));
  EXPECT_TRUE(matches(":scope > mid", midA));
  EXPECT_TRUE(matches(":scope > mid", midB));
  EXPECT_TRUE(doesNotMatch(":scope > a", childA));

  // :defined
  // In the implementation for FakeElement, the "unknown" element is special and returns
  // `isKnownType() == false`. The only element with this type is midUnknown.
  EXPECT_TRUE(matches(":defined", root));
  EXPECT_TRUE(matches(":defined", midA));
  EXPECT_TRUE(matches(":defined", midB));
  EXPECT_TRUE(matches(":defined", childA));
  EXPECT_TRUE(matches(":defined", childB));
  EXPECT_TRUE(doesNotMatch(":defined", midUnknown));
}

TEST_F(SelectorTests, PseudoClassSelectorNthChild) {
  // <root>
  // -> mid1 = <mid>
  //   -> child1 = <type1>
  //   -> child2 = <type2> (alternating 1/2 based on if number if even)
  //      ...
  //   -> child8 = <type2>
  FakeElement root("root");
  FakeElement mid1("mid");
  std::map<std::string, FakeElement> children;

  root.appendChild(mid1);
  for (int i = 1; i <= 8; ++i) {
    const std::string id = "child" + std::to_string(i);
    const std::string typeName = "type" + std::to_string((i - 1) % 2 + 1);
    children[id] = FakeElement(XMLQualifiedNameRef(typeName));
    mid1.appendChild(children[id]);
  }

  SCOPED_TRACE(testing::Message() << "*** Tree structure:\n" << root.printAsTree() << "\n");

  // :nth-child(An+B) without a selector
  EXPECT_TRUE(matches(":nth-child(1)", children["child1"]));
  EXPECT_TRUE(doesNotMatch(":nth-child(1)", root)) << "Should not match root element";

  EXPECT_TRUE(doesNotMatch(":nth-child(2n)", children["child1"]));
  EXPECT_TRUE(matches(":nth-child(2n)", children["child2"]));
  EXPECT_TRUE(doesNotMatch(":nth-child(2n)", children["child3"]));

  // :nth-child(An+B of S) with a selector
  EXPECT_TRUE(matches(":nth-child(1 of type1)", children["child1"]));
  EXPECT_TRUE(doesNotMatch(":nth-child(1 of type2)", children["child1"]));

  EXPECT_TRUE(doesNotMatch(":nth-child(2n of type1)", children["child1"]));
  EXPECT_TRUE(doesNotMatch(":nth-child(2n of type1)", children["child2"]));
  EXPECT_TRUE(matches(":nth-child(2n of type1)", children["child3"]));
  EXPECT_TRUE(doesNotMatch(":nth-child(2n of type1)", children["child5"]));

  // :nth-last-child(...)
  EXPECT_TRUE(doesNotMatch(":nth-last-child(1)", children["child1"]));
  EXPECT_TRUE(matches(":nth-last-child(1)", children["child8"]));
  EXPECT_TRUE(doesNotMatch(":nth-last-child(1)", root)) << "Should not match root element";

  EXPECT_TRUE(matches(":nth-last-child(2n)", children["child1"]));       // 8
  EXPECT_TRUE(doesNotMatch(":nth-last-child(2n)", children["child2"]));  // 7
  EXPECT_TRUE(matches(":nth-last-child(2n)", children["child7"]));       // 2
  EXPECT_TRUE(doesNotMatch(":nth-last-child(2n)", children["child8"]));  // 1

  // :nth-of-type(...)
  EXPECT_TRUE(matches(":nth-of-type(1)", children["child1"]));
  EXPECT_TRUE(matches(":nth-of-type(1)", children["child2"]));
  EXPECT_TRUE(doesNotMatch(":nth-of-type(1)", children["child3"]));
  EXPECT_TRUE(doesNotMatch(":nth-of-type(1)", children["child4"]));

  EXPECT_TRUE(doesNotMatch(":nth-of-type(2)", children["child1"]));
  EXPECT_TRUE(doesNotMatch(":nth-of-type(2)", children["child2"]));
  EXPECT_TRUE(matches(":nth-of-type(2)", children["child3"]));
  EXPECT_TRUE(matches(":nth-of-type(2)", children["child4"]));

  // [of S] is not supported for :nth-of-type
  EXPECT_TRUE(SelectorParser::Parse(":nth-of-type(1 of type1)").hasError());

  // :nth-last-of-type(...)
  EXPECT_TRUE(doesNotMatch(":nth-last-of-type(1)", children["child1"]));
  EXPECT_TRUE(doesNotMatch(":nth-last-of-type(1)", children["child2"]));
  EXPECT_TRUE(matches(":nth-last-of-type(1)", children["child8"]));
  EXPECT_TRUE(matches(":nth-last-of-type(1)", children["child7"]));
  EXPECT_TRUE(doesNotMatch(":nth-last-of-type(1)", children["child6"]));
  EXPECT_TRUE(doesNotMatch(":nth-last-of-type(1)", children["child5"]));

  // [of S] is not supported
  EXPECT_TRUE(SelectorParser::Parse(":nth-last-of-type(1 of type2)").hasError());

  // :first-of-type
  EXPECT_TRUE(matches(":first-of-type", children["child1"]));
  EXPECT_TRUE(matches(":first-of-type", children["child2"]));
  EXPECT_TRUE(doesNotMatch(":first-of-type", children["child3"]));
  EXPECT_TRUE(doesNotMatch(":first-of-type", children["child4"]));

  // :last-of-type
  EXPECT_TRUE(doesNotMatch(":last-of-type", children["child1"]));
  EXPECT_TRUE(doesNotMatch(":last-of-type", children["child2"]));
  EXPECT_TRUE(matches(":last-of-type", children["child8"]));
  EXPECT_TRUE(matches(":last-of-type", children["child7"]));

  // :only-of-type
  EXPECT_TRUE(doesNotMatch(":only-of-type", children["child1"]));
  EXPECT_TRUE(doesNotMatch(":only-of-type", children["child2"]));
  EXPECT_TRUE(matches(":only-of-type", mid1));
}

TEST(AnbValueTests, RequiresNonNegativeN) {
  const struct {
    AnbValue value;
    std::vector<int> expected;
  } cases[] = {
      {{-1, 3}, {1, 2, 3}}, {{2, 4}, {4, 6, 8}}, {{-2, 5}, {1, 3, 5}}, {{2, -3}, {1, 3, 5, 7}},
      {{-1, -3}, {}},       {{-1, 0}, {}},       {{0, 3}, {3}},        {{0, 0}, {}},
  };

  for (const auto& test : cases) {
    SCOPED_TRACE(test.value);
    std::vector<int> actual;
    for (int index = 1; index <= 8; ++index) {
      if (test.value.evaluate(index)) {
        actual.push_back(index);
      }
    }
    EXPECT_THAT(actual, ElementsAreArray(test.expected));
  }
}

TEST(AnbValueTests, RequiresPositiveChildIndex) {
  for (const AnbValue value : {AnbValue{1, 0}, AnbValue{-1, 3}, AnbValue{0, 0}}) {
    SCOPED_TRACE(value);
    EXPECT_EQ(value.evaluate(-1), 0);
    EXPECT_EQ(value.evaluate(0), 0);
  }
}

TEST(AnbValueTests, ExtremeCoefficients) {
  constexpr int kMin = std::numeric_limits<int>::min();
  constexpr int kMax = std::numeric_limits<int>::max();
  EXPECT_EQ((AnbValue{1, kMin}).evaluate(kMax), 1);
  EXPECT_EQ((AnbValue{2, kMin}).evaluate(2), 1);
  EXPECT_EQ((AnbValue{2, kMin}).evaluate(1), 0);
  EXPECT_EQ((AnbValue{kMin, kMax}).evaluate(kMax), 1);
  EXPECT_EQ((AnbValue{kMin, kMax}).evaluate(1), 0);
  EXPECT_EQ((AnbValue{-1, kMin}).evaluate(1), 0);
  EXPECT_EQ((AnbValue{kMax, kMin}).evaluate(kMax - 1), 1);
  EXPECT_EQ((AnbValue{kMax, kMin}).evaluate(kMax), 0);
}

TEST_F(SelectorTests, NthSelectorsRequireNonNegativeN) {
  FakeElement parent("div");
  std::vector<FakeElement> children;
  for (int index = 1; index <= 8; ++index) {
    children.emplace_back(index % 2 == 0 ? "p" : "span");
    parent.appendChild(children.back());
  }

  const struct {
    const char* selector;
    std::vector<int> expected;
  } cases[] = {
      {":nth-child(-n+3)", {1, 2, 3}},
      {":nth-child(2n+4)", {4, 6, 8}},
      {":nth-last-child(-n+3)", {6, 7, 8}},
      {":nth-last-child(2n+4)", {1, 3, 5}},
      {":nth-of-type(-n+3)", {1, 2, 3, 4, 5, 6}},
      {":nth-of-type(2n+4)", {7, 8}},
      {":nth-last-of-type(-n+3)", {3, 4, 5, 6, 7, 8}},
      {":nth-last-of-type(2n+4)", {1, 2}},
      {":nth-child(-n+3 of span)", {1, 3, 5}},
      {":nth-child(2n+4 of span)", {7}},
      {":nth-last-child(-n+3 of span)", {3, 5, 7}},
      {":nth-last-child(2n+4 of span)", {1}},
  };

  for (const auto& test : cases) {
    SCOPED_TRACE(test.selector);
    std::vector<int> actual;
    for (int index = 1; index <= 8; ++index) {
      if (matches(test.selector, children[index - 1])) {
        actual.push_back(index);
      }
    }
    EXPECT_THAT(actual, ElementsAreArray(test.expected));
  }
}

TEST_F(SelectorTests, PseudoClassSelectorNthChildNestedForgivingList) {
  // Setup: Create a simple tree structure
  FakeElement root("root");
  FakeElement parent("div");
  std::vector<FakeElement> children;

  root.appendChild(parent);
  // Create 5 children
  // - span
  // - p
  // - span
  // - p
  // - span
  for (int i = 1; i <= 5; ++i) {
    FakeElement child(i % 2 == 0 ? "p" : "span");
    children.push_back(child);
    parent.appendChild(child);
  }

  SCOPED_TRACE(testing::Message() << "*** Tree structure:\n" << root.printAsTree() << "\n");

  // Test :nth-child with an explicitly forgiving :is() list
  EXPECT_TRUE(matches(":nth-child(2 of :is(p, div, span))", children[1]))
      << "Should match 2nd child, which is a p element";
  EXPECT_TRUE(matches(":nth-child(3 of :is(span, :invalid, p))", children[2]))
      << "Should match 3rd child (span) despite invalid selector in list";
  EXPECT_FALSE(matches(":nth-child(1 of :is(p, :invalid))", children[0]))
      << "Should not match 1st child (span) as it doesn't match any valid selector in the list";

  // Test :nth-last-child with an explicitly forgiving :is() list
  EXPECT_TRUE(matches(":nth-last-child(2 of :is(p, span, :invalid))", children[3]))
      << "Should match 2nd-to-last child, which is a p element";
  EXPECT_TRUE(matches(":nth-last-child(1 of :is(span, :invalid, div))", children[4]))
      << "Should match last child (span) despite invalid selector in list";
  EXPECT_FALSE(matches(":nth-last-child(3 of :is(p, :invalid))", children[2]))
      << "Should not match 3rd-to-last child (span) as it doesn't match any valid selector in the "
         "list";

  // Test complex selectors within the nested forgiving list
  EXPECT_TRUE(matches(":nth-child(odd of :is(span, p[class], div > *))", children[2]))
      << "Should match 3rd child (span) with complex selectors in the list";
  EXPECT_TRUE(matches(":nth-last-child(even of :is(p, :invalid))", children[1]))
      << "Should match 2nd-to-last child (p) with complex selectors and an invalid selector";

  // Test with all invalid selectors
  EXPECT_FALSE(matches(":nth-child(1 of :is(:invalid1, :invalid2))", children[0]))
      << "Should not match when all selectors in the list are invalid";
  EXPECT_FALSE(matches(":nth-last-child(1 of :is(:invalid1, :invalid2))", children[4]))
      << "Should not match when all selectors in the list are invalid";
}

TEST_F(SelectorTests, PseudoClassSelectorIsNotWhereHas) {
  // <root>
  // -> mid1 = <mid>
  //   -> child1 = <type1>
  //   -> child2 = <type2> (alternating 1/2 based on if number if even)
  //      ...
  //   -> child8 = <type2>
  FakeElement root("root");
  FakeElement mid("mid");
  std::map<std::string, FakeElement> children;

  root.appendChild(mid);
  for (int i = 1; i <= 8; ++i) {
    const std::string id = "child" + std::to_string(i);
    const std::string typeName = "type" + std::to_string((i - 1) % 2 + 1);
    children[id] = FakeElement(XMLQualifiedNameRef(typeName));
    mid.appendChild(children[id]);
  }

  SCOPED_TRACE(testing::Message() << "*** Tree structure:\n" << root.printAsTree() << "\n");

  // :is(type1)
  EXPECT_TRUE(matches(":is(type1)", children["child1"]));
  EXPECT_FALSE(matches(":is(type1)", children["child2"]));

  // :not(type1)
  EXPECT_TRUE(matches(":not(type1)", children["child2"]));
  EXPECT_FALSE(matches(":not(type1)", children["child3"]));

  // :where(type1)
  EXPECT_TRUE(matches(":where(type1)", children["child1"]));
  EXPECT_FALSE(matches(":where(type1)", children["child2"]));

  // :has(> type1)
  EXPECT_TRUE(matches(":has(> type1)", mid));
  EXPECT_TRUE(doesNotMatch(":has(> type1)", root));
  EXPECT_TRUE(doesNotMatch(":has(> type1)", children["child1"]));

  // :has(type1) matches any element under the root that has a type1 child (either direct or
  // indirect)
  EXPECT_TRUE(matches(":has(type1)", root));
  EXPECT_TRUE(matches(":has(type1)", mid));
  EXPECT_TRUE(doesNotMatch(":has(type1)", children["child1"]));
}

TEST_F(SelectorTests, BudgetExhaustionDoesNotSatisfyNotHas) {
  FakeElement root("root");
  FakeElement child("child");
  root.appendChild(child);

  auto maybeSelector = SelectorParser::Parse(":not(:has(*))");
  ASSERT_THAT(maybeSelector, NoParseError());
  SelectorTraversalBudget budget(2);
  SelectorMatchOptions<FakeElement> options;
  options.traversalBudget = &budget;

  EXPECT_FALSE(maybeSelector.result().matches(root, options).matched);
  EXPECT_TRUE(budget.rejected());
}

TEST_F(SelectorTests, RelativeSelectorMatchingCoversSiblingAndColumnCombinators) {
  FakeElement root("root");
  FakeElement childA("a");
  FakeElement childB("b");
  FakeElement childC("c");

  root.appendChild(childA);
  root.appendChild(childB);
  root.appendChild(childC);

  SCOPED_TRACE(testing::Message() << "*** Tree structure:\n" << root.printAsTree() << "\n");

  auto typeCompound = [](const char* name) {
    CompoundSelector compound;
    compound.entries.emplace_back(TypeSelector(XMLQualifiedNameRef("", name)));
    return compound;
  };

  SelectorMatchOptions<FakeElement> options;
  options.relativeToElement = &childA;

  ComplexSelector relativeNextSiblingSelector;
  relativeNextSiblingSelector.entries.push_back(
      ComplexSelector::Entry{Combinator::NextSibling, typeCompound("b")});
  EXPECT_TRUE(relativeNextSiblingSelector.matches(childB, options));
  EXPECT_FALSE(relativeNextSiblingSelector.matches(childC, options));

  ComplexSelector relativeSubsequentSiblingSelector;
  relativeSubsequentSiblingSelector.entries.push_back(
      ComplexSelector::Entry{Combinator::SubsequentSibling, typeCompound("c")});
  EXPECT_TRUE(relativeSubsequentSiblingSelector.matches(childC, options));
  EXPECT_FALSE(relativeSubsequentSiblingSelector.matches(childB, options));

  ComplexSelector relativeColumnSelector;
  relativeColumnSelector.entries.push_back(
      ComplexSelector::Entry{Combinator::Column, typeCompound("b")});
  EXPECT_FALSE(relativeColumnSelector.matches(childB, options));

  ComplexSelector chainedColumnSelector;
  chainedColumnSelector.entries.push_back(
      ComplexSelector::Entry{Combinator::Descendant, typeCompound("root")});
  chainedColumnSelector.entries.push_back(
      ComplexSelector::Entry{Combinator::Column, typeCompound("b")});
  EXPECT_FALSE(chainedColumnSelector.matches(childB, SelectorMatchOptions<FakeElement>()));
}

TEST_F(SelectorTests, PseudoClassSelectorValidityCoversSupportedNames) {
  for (const char* ident :
       {"root", "empty", "first-child", "last-child", "only-child", "first-of-type", "last-of-type",
        "only-of-type", "link", "visited", "any-link", "hover", "active", "focus", "focus-visible",
        "focus-within"}) {
    PseudoClassSelector selector{RcString(ident)};
    EXPECT_TRUE(selector.isValid()) << ident;
  }

  PseudoClassSelector invalidNonFunction(RcString("unsupported"));
  EXPECT_FALSE(invalidNonFunction.isValid());
}

TEST_F(SelectorTests, PseudoClassSelectorValidityCoversAnbFunctionNames) {
  for (const char* ident : {"nth-child", "nth-last-child", "nth-of-type", "nth-last-of-type"}) {
    PseudoClassSelector selector{RcString(ident)};
    selector.argsIfFunction.emplace();
    selector.anbValueIfAnb = AnbValue{2, 1};
    EXPECT_TRUE(selector.isValid()) << ident;
  }

  PseudoClassSelector functionWithoutAnb(RcString("is"));
  functionWithoutAnb.argsIfFunction.emplace();
  EXPECT_FALSE(functionWithoutAnb.isValid());

  PseudoClassSelector invalidAnbFunction(RcString("nth-unknown"));
  invalidAnbFunction.argsIfFunction.emplace();
  invalidAnbFunction.anbValueIfAnb = AnbValue{2, 1};
  EXPECT_FALSE(invalidAnbFunction.isValid());
}

TEST_F(SelectorTests, DependsOnTextContent) {
  EXPECT_FALSE(dependsOnTextContent("text"));
  EXPECT_FALSE(dependsOnTextContent("text:first-child + rect, g > text"));
  EXPECT_FALSE(dependsOnTextContent("g:has(> text):not(.cls)"));

  EXPECT_TRUE(dependsOnTextContent("text:empty"));
  EXPECT_TRUE(dependsOnTextContent("rect, text:EMPTY + rect")) << "any entry in the list counts";
  EXPECT_TRUE(dependsOnTextContent("text:not(:empty)"));
  EXPECT_TRUE(dependsOnTextContent("g:has(> text:is(.a, :empty))"));
  EXPECT_TRUE(dependsOnTextContent(":nth-child(2 of :empty)"));
}

TEST_F(SelectorTests, DependsOnTreePosition) {
  EXPECT_FALSE(dependsOnTreePosition("rect"));
  EXPECT_FALSE(dependsOnTreePosition("#layer"));
  EXPECT_FALSE(dependsOnTreePosition(".cls"));
  EXPECT_FALSE(dependsOnTreePosition("rect#r1.cls[fill]"));
  EXPECT_FALSE(dependsOnTreePosition("rect, circle, #layer"));

  // Combinators match on ancestors or siblings.
  EXPECT_TRUE(dependsOnTreePosition("#layer rect"));
  EXPECT_TRUE(dependsOnTreePosition("svg > rect"));
  EXPECT_TRUE(dependsOnTreePosition("rect + rect"));
  EXPECT_TRUE(dependsOnTreePosition("rect ~ circle"));
  EXPECT_TRUE(dependsOnTreePosition("rect, #layer circle")) << "any entry in the list counts";

  // Structural pseudo-classes match on the element's place among its siblings.
  EXPECT_TRUE(dependsOnTreePosition("rect:first-child"));
  EXPECT_TRUE(dependsOnTreePosition(":nth-child(2)"));
  EXPECT_TRUE(dependsOnTreePosition("g:empty"));
  EXPECT_TRUE(dependsOnTreePosition(":root"));

  EXPECT_TRUE(dependsOnTreePosition(":scope"));
  EXPECT_TRUE(dependsOnPseudoTreePosition("focus-within"));
  EXPECT_TRUE(dependsOnPseudoTreePosition("lang"));
  EXPECT_TRUE(dependsOnTreePosition("g:has(> rect)"));

  // State pseudo-classes and pseudo-elements match on the element alone.
  EXPECT_FALSE(dependsOnPseudoTreePosition("hover"));
  EXPECT_FALSE(dependsOnPseudoTreePosition("visited"));
  EXPECT_FALSE(dependsOnPseudoTreePosition("any-link"));
  EXPECT_FALSE(dependsOnTreePosition("rect::before"));

  // `:is()`, `:not()` and `:where()` inherit the answer from the selectors inside them.
  EXPECT_FALSE(dependsOnTreePosition("rect:not(.cls)"));
  EXPECT_FALSE(dependsOnTreePosition("rect:is(.cls, #layer)"));
  EXPECT_TRUE(dependsOnTreePosition("rect:not(#layer circle)"));
  EXPECT_TRUE(dependsOnTreePosition("rect:is(circle, :first-child)"));
  EXPECT_TRUE(dependsOnTreePosition("rect:where(#layer > circle)"));

  // An unrecognized pseudo-class fails closed.
  EXPECT_TRUE(dependsOnPseudoTreePosition("future-pseudo-class"));
}

TEST_F(SelectorTests, SpecificityReflectsEditsToParsedPseudoArguments) {
  auto parsed = SelectorParser::Parse(":is(rect)");
  ASSERT_THAT(parsed, NoParseError());
  FakeElement rect("rect");
  const auto initial = parsed.result().matches(rect);
  EXPECT_THAT(initial.matched, testing::IsTrue());
  EXPECT_THAT(initial.specificity, SpecificityIs(Specificity::FromABC(0, 0, 1)));

  auto& entry = parsed.result().entries.front().entries.front().compoundSelector.entries.front();
  auto* pseudo = std::get_if<PseudoClassSelector>(&entry);
  ASSERT_THAT(pseudo, ::testing::NotNull());
  ASSERT_THAT(pseudo->selector, ::testing::NotNull());
  auto unmatched = SelectorParser::Parse("#other");
  ASSERT_THAT(unmatched, NoParseError());
  pseudo->selector->entries.push_back(std::move(unmatched.result().entries.front()));

  const auto edited = parsed.result().matches(rect);
  EXPECT_THAT(edited.matched, testing::IsTrue());
  EXPECT_THAT(edited.specificity, SpecificityIs(Specificity::FromABC(1, 0, 0)));
}

TEST_F(SelectorTests, Specificity) {
  EXPECT_THAT(computeSpecificity("test"), SpecificityIs(Specificity::FromABC(0, 0, 1)));
  EXPECT_THAT(computeSpecificity(".test"), SpecificityIs(Specificity::FromABC(0, 1, 0)));
  EXPECT_THAT(computeSpecificity("#test"), SpecificityIs(Specificity::FromABC(1, 0, 0)));
  EXPECT_THAT(computeSpecificity("::after"), SpecificityIs(Specificity::FromABC(0, 0, 1)));
  EXPECT_THAT(computeSpecificity(":nth-child(odd)"), SpecificityIs(Specificity::FromABC(0, 1, 0)));
  EXPECT_THAT(computeSpecificity("a[attr=value]"), SpecificityIs(Specificity::FromABC(0, 1, 1)));

  EXPECT_THAT(computeSpecificity("*"), SpecificityIs(Specificity::FromABC(0, 0, 0)))
      << "Universal selectors are ignored";

  EXPECT_THAT(computeSpecificity("* > a#b.class::after"),
              SpecificityIs(Specificity::FromABC(1, 1, 2)));

  // For lists, the max specificity is computed.
  EXPECT_THAT(computeSpecificity("a, .test, #test"), SpecificityIs(Specificity::FromABC(1, 0, 0)));
  EXPECT_THAT(computeSpecificity("a, :nth-child(2)"), SpecificityIs(Specificity::FromABC(0, 1, 0)));

  // Validate pseudo-classes that change the specificity
  EXPECT_THAT(computeSpecificity(":is(a)"), SpecificityIs(Specificity::FromABC(0, 0, 1)));
  EXPECT_THAT(computeSpecificity(":not(a, #b)"), SpecificityIs(Specificity::FromABC(1, 0, 0)));
  EXPECT_THAT(computeSpecificity(":where(a)"), SpecificityIs(Specificity::FromABC(0, 0, 0)));

  // :nth-child(An+B) and :nth-of-type(An+B) have a specificity of 0,1,0, unless a selector is
  // specified, in which case the specificity of the selector is added.
  EXPECT_THAT(computeSpecificity(":nth-child(2n)"), SpecificityIs(Specificity::FromABC(0, 1, 0)));
  EXPECT_THAT(computeSpecificity(":nth-last-child(2n+1)"),
              SpecificityIs(Specificity::FromABC(0, 1, 0)));

  EXPECT_THAT(computeSpecificity(":nth-child(2n of #a)"),
              SpecificityIs(Specificity::FromABC(1, 1, 0)));
  EXPECT_THAT(computeSpecificity(":nth-last-child(2n+1 of a, [attr=value])"),
              SpecificityIs(Specificity::FromABC(0, 2, 0)));

  // S:nth-child(An+B) and :nth-child(An+B of S) have the same specificity but different behavior.
  EXPECT_THAT(computeSpecificity(":nth-child(2n+1 of S)"),
              SpecificityIs(Specificity::FromABC(0, 1, 1)));
  EXPECT_THAT(computeSpecificity("S:nth-child(2n+1)"),
              SpecificityIs(Specificity::FromABC(0, 1, 1)));

  // :has(<relative-selector>) has the specificity of the most specific selector in the list.
  EXPECT_THAT(computeSpecificity(":has(> a)"), SpecificityIs(Specificity::FromABC(0, 0, 1)));
  EXPECT_THAT(computeSpecificity(":has(> a#b, > c)"), SpecificityIs(Specificity::FromABC(1, 0, 1)));
}

TEST_F(SelectorTests, SelectorListMatchesReturnsHighestSpecificity) {
  FakeElement rect("rect");
  rect.setId("target");
  rect.setClassName("cls");

  auto parsed = SelectorParser::Parse("rect, .cls, #target");
  ASSERT_THAT(parsed, NoParseError());

  const SelectorMatchResult match = parsed.result().matches(rect);
  EXPECT_TRUE(match.matched);
  EXPECT_THAT(match.specificity, SpecificityIs(Specificity::FromABC(1, 0, 0)));
}

TEST_F(SelectorTests, CompoundSelectorEntriesChargeSharedWorkBudget) {
  FakeElement rect("rect");
  rect.setId("target");
  rect.setClassName("a b c d e");

  auto parsed = SelectorParser::Parse("rect#target.a.b.c.d.e");
  ASSERT_THAT(parsed, NoParseError());

  // 1 candidate + 7 compound entries + 5 class scans (1 chunk each) = 13 steps.
  SelectorTraversalBudget tight(6);
  SelectorMatchOptions<FakeElement> options;
  options.traversalBudget = &tight;
  EXPECT_FALSE(parsed.result().matches(rect, options).matched);
  EXPECT_TRUE(tight.rejected());
  EXPECT_EQ(tight.steps(), 6u);

  SelectorTraversalBudget sufficient(32);
  options.traversalBudget = &sufficient;
  EXPECT_TRUE(parsed.result().matches(rect, options).matched);
  EXPECT_FALSE(sufficient.rejected());
  EXPECT_EQ(sufficient.steps(), 13u);
}

TEST_F(SelectorTests, LongClassAndAttributeValuesChargeChunkedWorkBudget) {
  FakeElement rect("rect");
  const std::string longClasses = std::string(1024, 'x') + " target";
  const std::string longAttr = std::string(1024, 'y') + "needle";
  rect.setClassName(RcString(longClasses));
  rect.setAttribute("data-payload", RcString(longAttr));

  {
    auto parsed = SelectorParser::Parse(".target");
    ASSERT_THAT(parsed, NoParseError());

    SelectorTraversalBudget tight(5);
    SelectorMatchOptions<FakeElement> options;
    options.traversalBudget = &tight;
    EXPECT_FALSE(parsed.result().matches(rect, options).matched);
    EXPECT_TRUE(tight.rejected());
    EXPECT_EQ(tight.steps(), 5u);

    SelectorTraversalBudget sufficient(64);
    options.traversalBudget = &sufficient;
    EXPECT_TRUE(parsed.result().matches(rect, options).matched);
    EXPECT_FALSE(sufficient.rejected());
    EXPECT_GT(sufficient.steps(), 16u);
  }

  {
    auto parsed = SelectorParser::Parse("[data-payload*='needle']");
    ASSERT_THAT(parsed, NoParseError());

    SelectorTraversalBudget tight(5);
    SelectorMatchOptions<FakeElement> options;
    options.traversalBudget = &tight;
    EXPECT_FALSE(parsed.result().matches(rect, options).matched);
    EXPECT_TRUE(tight.rejected());
    EXPECT_EQ(tight.steps(), 5u);

    SelectorTraversalBudget sufficient(64);
    options.traversalBudget = &sufficient;
    EXPECT_TRUE(parsed.result().matches(rect, options).matched);
    EXPECT_FALSE(sufficient.rejected());
    EXPECT_GT(sufficient.steps(), 16u);
  }
}

TEST_F(SelectorTests, WhitespaceTokenMatchStopsEarlyAndBoundsWhitespaceRuns) {
  // Early match on a long tail only charges the matched prefix.
  {
    FakeElement rect("rect");
    const std::string value = "hit " + std::string(1024, 'x');
    rect.setClassName(RcString(value));
    rect.setAttribute("data-tokens", RcString(value));

    for (const char* selectorText : {".hit", "[data-tokens~='hit']"}) {
      SCOPED_TRACE(selectorText);
      auto parsed = SelectorParser::Parse(selectorText);
      ASSERT_THAT(parsed, NoParseError());

      // 1 candidate + 1 compound entry + 1 first-chunk step = 3 steps total.
      SelectorTraversalBudget tight(3);
      SelectorMatchOptions<FakeElement> options;
      options.traversalBudget = &tight;
      EXPECT_TRUE(parsed.result().matches(rect, options).matched);
      EXPECT_FALSE(tight.rejected());
      EXPECT_EQ(tight.steps(), 3u);
    }
  }

  // Long whitespace-only prefix exhausts a tight budget before reaching the trailing token.
  {
    FakeElement rect("rect");
    const std::string spaces = std::string(1024, ' ') + "hit";
    rect.setClassName(RcString(spaces));
    rect.setAttribute("data-tokens", RcString(spaces));

    for (const char* selectorText : {".hit", "[data-tokens~='hit']"}) {
      SCOPED_TRACE(selectorText);
      auto parsed = SelectorParser::Parse(selectorText);
      ASSERT_THAT(parsed, NoParseError());

      SelectorTraversalBudget tight(5);
      SelectorMatchOptions<FakeElement> options;
      options.traversalBudget = &tight;
      EXPECT_FALSE(parsed.result().matches(rect, options).matched);
      EXPECT_TRUE(tight.rejected());
      EXPECT_EQ(tight.steps(), 5u);
    }
  }
}

TEST_F(SelectorTests, WildcardAttributeAndCaseInsensitiveSubstringRespectBudget) {
  // Wildcard namespace attribute selector charges per matched attribute.
  {
    FakeElement rect("rect");
    for (int i = 0; i < 8; ++i) {
      rect.setAttribute(XMLQualifiedNameRef(RcString("ns" + std::to_string(i)), "tag"), "miss");
    }
    rect.setAttribute(XMLQualifiedNameRef("ns8", "tag"), "hit");

    auto parsed = SelectorParser::Parse("[*|tag='hit']");
    ASSERT_THAT(parsed, NoParseError());

    SelectorTraversalBudget tight(5);
    SelectorMatchOptions<FakeElement> options;
    options.traversalBudget = &tight;
    EXPECT_FALSE(parsed.result().matches(rect, options).matched);
    EXPECT_TRUE(tight.rejected());
    EXPECT_EQ(tight.steps(), 5u);

    SelectorTraversalBudget sufficient(64);
    options.traversalBudget = &sufficient;
    EXPECT_TRUE(parsed.result().matches(rect, options).matched);
    EXPECT_FALSE(sufficient.rejected());
  }

  // Pathological case-insensitive substring match is rejected by a tight budget and runs in
  // linear time when admitted.
  {
    FakeElement rect("rect");
    rect.setAttribute("data-blob", RcString(std::string(16000, 'a')));
    const std::string selectorText = "[data-blob*='" + std::string(8000, 'A') + "b' i]";
    auto parsed = SelectorParser::Parse(selectorText);
    ASSERT_THAT(parsed, NoParseError());

    SelectorTraversalBudget tight(20);
    SelectorMatchOptions<FakeElement> options;
    options.traversalBudget = &tight;
    EXPECT_FALSE(parsed.result().matches(rect, options).matched);
    EXPECT_TRUE(tight.rejected());
    EXPECT_EQ(tight.steps(), 20u);

    SelectorTraversalBudget sufficient(1024);
    options.traversalBudget = &sufficient;
    EXPECT_FALSE(parsed.result().matches(rect, options).matched);
    EXPECT_FALSE(sufficient.rejected());
    EXPECT_GT(sufficient.steps(), 300u);
  }
}

TEST_F(SelectorTests, CaseSensitiveSubstringMatchHandlesRepetitiveText) {
  // A repetitive value and a needle that almost matches at every offset, admitted by the default
  // budget.
  constexpr std::size_t kValueBytes = 256 * 1024;
  constexpr std::size_t kNeedleBytes = 128 * 1024;

  FakeElement rect("rect");
  rect.setAttribute("data-blob", RcString(std::string(kValueBytes, 'a')));
  auto parsed = SelectorParser::Parse("[data-blob*='" + std::string(kNeedleBytes, 'a') + "b']");
  ASSERT_THAT(parsed, NoParseError());

  SelectorTraversalBudget budget;
  SelectorMatchOptions<FakeElement> options;
  options.traversalBudget = &budget;
  EXPECT_FALSE(parsed.result().matches(rect, options).matched);
  EXPECT_FALSE(budget.rejected());

  // The same search still finds a needle that is present, at the end of the value.
  rect.setAttribute("data-blob", RcString(std::string(kValueBytes, 'a') + "b"));
  EXPECT_TRUE(parsed.result().matches(rect, options).matched);
  EXPECT_FALSE(budget.rejected());
}

TEST_F(SelectorTests, SubstringAttributeSelectorBuildsPrefixTableOnceAcrossElements) {
  constexpr std::size_t kElementCount = 200;
  std::vector<FakeElement> elements;
  elements.reserve(kElementCount);
  for (std::size_t i = 0; i < kElementCount; ++i) {
    FakeElement rect("rect");
    std::string value;
    if (i % 4 == 1) {
      value = "aabaabaac_" + std::to_string(i);
    } else if (i % 4 == 3) {
      value = "AaBaAbAaC_" + std::to_string(i);
    } else {
      value = "aabaabaab_" + std::to_string(i);
    }
    rect.setAttribute(XMLQualifiedName("data-tag"), RcString(value));
    rect.setAttribute(XMLQualifiedName("ns", "tag"), RcString(value));
    elements.push_back(std::move(rect));
  }

  struct Case {
    std::string_view selector;
    std::size_t expectedMatches;
    std::size_t expectedTotalTableBuilds;
  };

  const std::array<Case, 6> cases = {{
      {"[data-tag*='aabaac']", 50, 1},
      {"[data-tag*='AABAAC' i]", 100, 1},
      {"[*|tag*='AABAAC' i]", 100, 1},
      {"[data-tag^='aabaab']", 150, 0},
      {"[data-tag='aabaabaac_1']", 1, 0},
      {"[data-tag*='']", 0, 0},
  }};

  for (const Case& testCase : cases) {
    SCOPED_TRACE(testCase.selector);
    const std::size_t before = css::details::SubstringPrefixTableBuildsForTesting();
    auto parsed = SelectorParser::Parse(testCase.selector);
    ASSERT_THAT(parsed, NoParseError());
    const std::size_t afterParse = css::details::SubstringPrefixTableBuildsForTesting();

    const Selector selectorCopy = parsed.result();
    std::size_t matchedCount = 0;
    for (const FakeElement& element : elements) {
      if (selectorCopy.matches(element).matched) {
        ++matchedCount;
      }
    }
    const std::size_t afterMatches = css::details::SubstringPrefixTableBuildsForTesting();

    EXPECT_EQ(matchedCount, testCase.expectedMatches);
    EXPECT_EQ(afterMatches - before, testCase.expectedTotalTableBuilds);
    EXPECT_EQ(afterMatches - afterParse, 0u);
  }
}

/// Character folds performed by one failed search of `a...a` for `a...ab`, the input that makes a
/// restarting search compare the whole needle at every offset.
std::size_t SubstringSearchFolds(std::size_t valueBytes, std::size_t needleBytes) {
  std::size_t folds = 0;
  const std::string value(valueBytes, 'a');
  const std::string needle = std::string(needleBytes, 'a') + "b";
  EXPECT_FALSE(css::details::ContainsLinear(value, needle, [&folds](char ch) {
    ++folds;
    return ch;
  }));
  return folds;
}

TEST(AttributeSubstringSearch, WorkIsLinearInValueAndNeedleLength) {
  // The search folds each value character and each needle character a fixed number of times. A
  // search that restarts at every offset needs about 4096 x 2048 comparisons for the first input.
  EXPECT_LE(SubstringSearchFolds(4096, 2048), 8u * (4096 + 2049));
  EXPECT_LE(SubstringSearchFolds(8192, 4096), 8u * (8192 + 4097));
  EXPECT_LE(SubstringSearchFolds(65536, 32768), 8u * (65536 + 32769));
}

TEST(AttributeSubstringSearch, FindsNeedlesAtEveryPosition) {
  static_assert(std::is_nothrow_copy_constructible_v<AttributeSelector>);
  static_assert(std::is_nothrow_copy_assignable_v<AttributeSelector>);
  static_assert(std::is_nothrow_move_constructible_v<AttributeSelector>);
  static_assert(std::is_nothrow_move_assignable_v<AttributeSelector>);
  static_assert(std::is_nothrow_move_constructible_v<AttributeSelector::Matcher>);
  static_assert(std::is_nothrow_move_assignable_v<AttributeSelector::Matcher>);

  const auto identity = [](char ch) { return ch; };
  const auto lower = [](char ch) {
    return (ch >= 'A' && ch <= 'Z') ? static_cast<char>(ch - 'A' + 'a') : ch;
  };
  EXPECT_TRUE(css::details::ContainsLinear("abcabd", "", identity));
  EXPECT_TRUE(css::details::ContainsLinear("abcabd", "abc", identity));
  EXPECT_TRUE(css::details::ContainsLinear("abcabd", "abd", identity));
  EXPECT_TRUE(css::details::ContainsLinear("aabaabaac", "aabaac", identity));
  EXPECT_FALSE(css::details::ContainsLinear("abcabd", "abe", identity));
  EXPECT_FALSE(css::details::ContainsLinear("ab", "abc", identity));
  EXPECT_FALSE(css::details::ContainsLinear("abcabd", "ABD", identity));
  EXPECT_TRUE(css::details::ContainsLinear("abcabd", "ABD", lower));

  const std::vector<std::size_t> lps = css::details::BuildSubstringPrefixTable("aabaac", identity);
  const std::size_t beforePrebuilt = css::details::SubstringPrefixTableBuildsForTesting();
  EXPECT_TRUE(css::details::ContainsLinear("abc", "", std::span<const std::size_t>{}, identity));
  EXPECT_TRUE(css::details::ContainsLinear("aabaabaac", "aabaac", lps, identity));
  EXPECT_FALSE(css::details::ContainsLinear("aabaabaab", "aabaac", lps, identity));
  EXPECT_EQ(css::details::SubstringPrefixTableBuildsForTesting(), beforePrebuilt);
}

TEST_F(SelectorTests, SubstringAttributeSelectorMutatedMatcherFallsBackUntilReprepared) {
  auto parsed = SelectorParser::Parse("[data-tag*='aabaac']");
  ASSERT_THAT(parsed, NoParseError());

  auto& entry = parsed.result().entries.front().entries.front().compoundSelector.entries.front();
  auto* attribute = std::get_if<AttributeSelector>(&entry);
  ASSERT_THAT(attribute, testing::NotNull());
  ASSERT_THAT(attribute->matcher, testing::Optional(testing::_));

  FakeElement oldTarget("rect");
  oldTarget.setAttribute("data-tag", "xxaabaacyy");
  FakeElement newTarget("rect");
  newTarget.setAttribute("data-tag", "xxxyzzxyyy");
  FakeElement upperTarget("rect");
  upperTarget.setAttribute("data-tag", "XXXYZZXYYY");

  // Mutating `value` directly without calling `prepare()` must not read the stale prefix table.
  attribute->matcher->value = "xyzzxy";
  EXPECT_THAT(parsed.result().matches(oldTarget).matched, testing::IsFalse());
  EXPECT_THAT(parsed.result().matches(newTarget).matched, testing::IsTrue());
  EXPECT_THAT(parsed.result().matches(upperTarget).matched, testing::IsFalse());

  // Re-preparing updates the cached table so subsequent matches do not rebuild it.
  attribute->matcher->prepare();
  const std::size_t afterReprepare = css::details::SubstringPrefixTableBuildsForTesting();
  EXPECT_THAT(parsed.result().matches(newTarget).matched, testing::IsTrue());
  EXPECT_THAT(parsed.result().matches(oldTarget).matched, testing::IsFalse());
  EXPECT_EQ(css::details::SubstringPrefixTableBuildsForTesting(), afterReprepare);

  // Toggling `caseInsensitive` directly without calling `prepare()` also falls back safely.
  attribute->matcher->caseInsensitive = true;
  EXPECT_THAT(parsed.result().matches(upperTarget).matched, testing::IsTrue());
}

TEST_F(SelectorTests, FirstLetterAndFirstLinePseudoElementValidityAndMatching) {
  EXPECT_TRUE(PseudoElementSelector(RcString("first-letter")).isValid());
  EXPECT_TRUE(PseudoElementSelector(RcString("FIRST-LINE")).isValid());
  EXPECT_FALSE(PseudoElementSelector(RcString("before")).isValid());
  EXPECT_FALSE(PseudoElementSelector(RcString("after")).isValid());

  PseudoElementSelector funcPseudo(RcString("first-letter"));
  funcPseudo.argsIfFunction.emplace();
  EXPECT_FALSE(funcPseudo.isValid());

  // Placement validation: only valid on the trailing compound and at most one.
  auto isValidComplex = [](std::string_view input) {
    auto parsed = SelectorParser::Parse(input);
    return parsed.hasResult() && !parsed.result().entries.empty() &&
           parsed.result().entries.front().isValid();
  };
  EXPECT_TRUE(isValidComplex("text::first-letter"));
  EXPECT_TRUE(isValidComplex("text::first-line"));
  EXPECT_TRUE(isValidComplex("text:first-letter"));
  EXPECT_TRUE(isValidComplex("text:first-line"));
  EXPECT_FALSE(isValidComplex("text::first-letter tspan"));
  EXPECT_FALSE(isValidComplex("text::first-letter::first-line"));
  EXPECT_FALSE(isValidComplex("text::first-letter.foo"));
  EXPECT_FALSE(isValidComplex("text::first-letter#bar"));
  EXPECT_FALSE(isValidComplex("text::first-letter[a=b]"));
  EXPECT_FALSE(isValidComplex("text::first-letter:first-child"));
  EXPECT_FALSE(isValidComplex("text:not(text::first-letter)"));

  FakeElement text("text");
  text.setClassName("hero");
  FakeElement skippedText("text");
  skippedText.setClassName("skip");

  const Selector firstLetter = SelectorParser::Parse("text:not(.skip)::first-letter").result();
  const Selector firstLine = SelectorParser::Parse("text:first-line").result();
  const Selector plainText = SelectorParser::Parse("text").result();

  // Ordinary matching never matches pseudo-element selectors.
  EXPECT_FALSE(firstLetter.matches(text).matched);
  EXPECT_FALSE(firstLine.matches(text).matched);
  EXPECT_TRUE(plainText.matches(text).matched);

  SelectorMatchOptions<FakeElement> letterOpts;
  letterOpts.pseudoElement = PseudoElementKind::FirstLetter;
  EXPECT_TRUE(firstLetter.matches(text, letterOpts).matched);
  EXPECT_FALSE(firstLetter.matches(skippedText, letterOpts).matched);
  EXPECT_FALSE(firstLine.matches(text, letterOpts).matched);
  EXPECT_FALSE(plainText.matches(text, letterOpts).matched);

  SelectorMatchOptions<FakeElement> lineOpts;
  lineOpts.pseudoElement = PseudoElementKind::FirstLine;
  EXPECT_TRUE(firstLine.matches(text, lineOpts).matched);
  EXPECT_FALSE(firstLetter.matches(text, lineOpts).matched);
  EXPECT_FALSE(plainText.matches(text, lineOpts).matched);
}

TEST_F(SelectorTests, PseudoClassSelectorLinkAndLang) {
  FakeElement root("svg");
  root.setAttribute(XMLQualifiedNameRef("xml", "lang"), "en-Latn-US");

  FakeElement link("a");
  link.setAttribute("href", "https://example.com");
  FakeElement plainAnchor("a");
  FakeElement resetLang("g");
  resetLang.setAttribute(XMLQualifiedNameRef("xml", "lang"), "");
  FakeElement swiss("g");
  swiss.setAttribute(XMLQualifiedNameRef("xml", "lang"), "de-CH");
  FakeElement singleton("g");
  singleton.setAttribute(XMLQualifiedNameRef("xml", "lang"), "en-x-US");

  root.appendChild(link);
  root.appendChild(plainAnchor);
  root.appendChild(resetLang);
  root.appendChild(swiss);
  root.appendChild(singleton);

  EXPECT_TRUE(matches(":link", link));
  EXPECT_TRUE(matches(":any-link", link));
  EXPECT_FALSE(matches(":visited", link));
  EXPECT_FALSE(matches(":link", plainAnchor));
  EXPECT_FALSE(matches(":any-link", plainAnchor));

  // Inherited xml:lang and RFC 4647 extended filtering.
  EXPECT_TRUE(matches(":lang(en)", link));
  EXPECT_TRUE(matches(":lang(EN-us)", link));
  EXPECT_FALSE(matches(":lang(fr)", link));
  EXPECT_TRUE(matches(":lang(fr, \"en-US\")", link));
  EXPECT_FALSE(matches(":lang(en)", resetLang));
  EXPECT_FALSE(matches(":lang(\"*\")", resetLang));
  EXPECT_TRUE(matches(":lang(\"\")", resetLang));
  EXPECT_TRUE(matches(":lang(fr, \"\")", resetLang));
  EXPECT_FALSE(matches(":lang(\"\")", link));
  EXPECT_TRUE(matches(":lang(\"*-CH\")", swiss));
  EXPECT_FALSE(matches(":lang(en-US)", singleton));
  EXPECT_TRUE(matches(":lang(en)", singleton));

  // `:lang("")` matches elements with no inherited language, but fails closed when traversal
  // budget is exhausted before ancestor resolution completes.
  FakeElement untaggedRoot("svg");
  FakeElement untaggedGroup("g");
  FakeElement untaggedChild("rect");
  untaggedRoot.appendChild(untaggedGroup);
  untaggedGroup.appendChild(untaggedChild);

  EXPECT_TRUE(matches(":lang(\"\")", untaggedChild));
  EXPECT_FALSE(matches(":lang(\"*\")", untaggedChild));

  const auto emptyLangSelector = SelectorParser::Parse(":lang(\"\")");
  ASSERT_THAT(emptyLangSelector, NoParseError());
  SelectorTraversalBudget exhaustedBudget(1);
  SelectorMatchOptions<FakeElement> budgetedOptions;
  budgetedOptions.traversalBudget = &exhaustedBudget;
  EXPECT_FALSE(emptyLangSelector.result().matches(untaggedChild, budgetedOptions).matched);
  EXPECT_TRUE(exhaustedBudget.rejected());
}

TEST_F(SelectorTests, NestingSelectorMatchesScopeWithZeroSpecificity) {
  FakeElement root("svg");
  FakeElement group("g");
  FakeElement child("rect");
  root.appendChild(group);
  group.appendChild(child);

  const auto standalone = SelectorParser::Parse("&");
  ASSERT_THAT(standalone, NoParseError());
  EXPECT_TRUE(standalone.result().dependsOnTreePosition());
  EXPECT_EQ(Specificity(standalone.result().maxSpecificity()), Specificity::FromABC(0, 0, 0));
  EXPECT_TRUE(standalone.result().matches(root).matched);
  EXPECT_FALSE(standalone.result().matches(group).matched);

  SelectorMatchOptions<FakeElement> scoped;
  scoped.scopeElement = &group;
  EXPECT_FALSE(standalone.result().matches(root, scoped).matched);
  EXPECT_TRUE(standalone.result().matches(group, scoped).matched);

  const auto childOfScope = SelectorParser::Parse("& > rect");
  ASSERT_THAT(childOfScope, NoParseError());
  EXPECT_EQ(Specificity(childOfScope.result().maxSpecificity()), Specificity::FromABC(0, 0, 1));
  EXPECT_TRUE(childOfScope.result().matches(child, scoped).matched);
  EXPECT_FALSE(childOfScope.result().matches(child).matched);
}

TEST_F(SelectorTests, OfTypePseudoClassesRespectPrefixWithoutNamespaceUri) {
  FakeElement root("root");
  FakeElement foreignRect(XMLQualifiedNameRef("f", "rect"));
  FakeElement plainRect("rect");
  root.appendChild(foreignRect);
  root.appendChild(plainRect);

  EXPECT_TRUE(matches(":nth-of-type(1)", plainRect));
  EXPECT_TRUE(matches(":nth-last-of-type(1)", plainRect));
  EXPECT_TRUE(matches(":first-of-type", plainRect));
  EXPECT_TRUE(matches(":last-of-type", plainRect));
  EXPECT_TRUE(matches(":only-of-type", plainRect));
  EXPECT_TRUE(matches(":nth-of-type(1)", foreignRect));
  EXPECT_TRUE(matches(":only-of-type", foreignRect));

  FakeElement caseRoot("root");
  FakeElement upper(XMLQualifiedNameRef("f", "Widget"));
  FakeElement lower(XMLQualifiedNameRef("f", "widget"));
  caseRoot.appendChild(upper);
  caseRoot.appendChild(lower);
  for (const FakeElement& element : {upper, lower}) {
    EXPECT_TRUE(matches(":nth-of-type(1)", element));
    EXPECT_TRUE(matches(":nth-last-of-type(1)", element));
    EXPECT_TRUE(matches(":first-of-type", element));
    EXPECT_TRUE(matches(":last-of-type", element));
    EXPECT_TRUE(matches(":only-of-type", element));
  }
}

}  // namespace donner::css::parser
