#include "donner/svg/parser/ListParser.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <string>
#include <vector>

#include "donner/base/tests/ScopedCtypeLocale.h"

namespace donner::svg::parser {

using testing::ElementsAre;
using testing::IsEmpty;

// Helper function to collect parsed items into a vector and check for success
std::vector<std::string> ParseToList(std::string_view str) {
  std::vector<std::string> result;
  std::optional<ParseDiagnostic> error =
      ListParser::Parse(str, [&](const css::ComponentValue& /*item*/, std::string_view source) {
        result.emplace_back(source);
      });
  EXPECT_FALSE(error.has_value()) << "Parsing failed unexpectedly for '" << str
                                  << "': " << error.value_or(ParseDiagnostic{});
  return result;
}

// Helper function to check if parsing fails as expected and optionally check error details
void ExpectParseFailure(std::string_view str,
                        std::optional<std::string_view> expectedReason = std::nullopt,
                        std::optional<size_t> expectedOffset = std::nullopt) {
  std::vector<std::string> result;
  std::optional<ParseDiagnostic> error =
      ListParser::Parse(str, [&](const css::ComponentValue& /*item*/, std::string_view source) {
        result.emplace_back(source);  // Collect items even on failure for debugging
      });
  EXPECT_TRUE(error.has_value()) << "Parsing succeeded unexpectedly for: " << str;
  if (error.has_value()) {
    if (expectedReason) {
      EXPECT_EQ(error->reason, expectedReason.value());
    }
    if (expectedOffset) {
      EXPECT_EQ(error->range.start.offset, expectedOffset.value());
    }
  }
}

TEST(ListParser, EmptyString) {
  EXPECT_THAT(ParseToList(""), IsEmpty());
  EXPECT_THAT(ParseToList(" "), IsEmpty());
  EXPECT_THAT(ParseToList("\t\n "), IsEmpty());
}

TEST(ListParser, SingleItem) {
  EXPECT_THAT(ParseToList("item1"), ElementsAre("item1"));
  EXPECT_THAT(ParseToList(" item1"), ElementsAre("item1"));
  EXPECT_THAT(ParseToList("item1 "), ElementsAre("item1"));
  EXPECT_THAT(ParseToList("  item1  "), ElementsAre("item1"));
  EXPECT_THAT(ParseToList("0.0"), ElementsAre("0.0"));
}

TEST(ListParser, CommaSeparated) {
  EXPECT_THAT(ParseToList("item1,item2"), ElementsAre("item1", "item2"));
  EXPECT_THAT(ParseToList("item1, item2"), ElementsAre("item1", "item2"));
  EXPECT_THAT(ParseToList("item1 ,item2"), ElementsAre("item1", "item2"));
  EXPECT_THAT(ParseToList("item1 , item2"), ElementsAre("item1", "item2"));
  EXPECT_THAT(ParseToList("  item1  ,  item2  "), ElementsAre("item1", "item2"));
  EXPECT_THAT(ParseToList("0.0, 0.0"), ElementsAre("0.0", "0.0"));
  EXPECT_THAT(ParseToList("1,2,3"), ElementsAre("1", "2", "3"));
}

// Separators do not depend on the process locale: a no-break space byte (0xA0), which a UTF-8
// locale on macOS classifies as space, is part of the item.
TEST(ListParser, SeparatorsDoNotDependOnLocale) {
  ForEachCtypeLocaleForTesting(
      [] { EXPECT_THAT(ParseToList("a\xA0z c"), ElementsAre("a\xA0z", "c")); });
}

// Items are separated by CSS whitespace (space, tab, line feed, carriage return, form feed) and
// commas, as in the SVG 2 value syntax of the text positioning attributes. A vertical tab is an
// item of its own, which no caller accepts.
TEST(ListParser, VerticalTabDoesNotSeparate) {
  EXPECT_THAT(ParseToList("a\vb c"), ElementsAre("a", "\v", "b", "c"));
  EXPECT_THAT(ParseToList("a\fb\rc"), ElementsAre("a", "b", "c"));
}

TEST(ListParser, SpaceSeparated) {
  EXPECT_THAT(ParseToList("item1 item2"), ElementsAre("item1", "item2"));
  EXPECT_THAT(ParseToList("item1  item2"), ElementsAre("item1", "item2"));
  EXPECT_THAT(ParseToList(" item1 item2 "), ElementsAre("item1", "item2"));
  EXPECT_THAT(ParseToList("1.0 2.0 3.0"), ElementsAre("1.0", "2.0", "3.0"));
  EXPECT_THAT(ParseToList("1.0    2.0    3.0"), ElementsAre("1.0", "2.0", "3.0"));
}

TEST(ListParser, MixedSeparators) {
  EXPECT_THAT(ParseToList("item1,item2 item3"), ElementsAre("item1", "item2", "item3"));
  EXPECT_THAT(ParseToList("item1 item2,item3"), ElementsAre("item1", "item2", "item3"));
  EXPECT_THAT(ParseToList("item1 item2 , item3"), ElementsAre("item1", "item2", "item3"));
  EXPECT_THAT(ParseToList("item1 , item2 item3"), ElementsAre("item1", "item2", "item3"));
  EXPECT_THAT(ParseToList("  item1  ,  item2   item3 "), ElementsAre("item1", "item2", "item3"));
  EXPECT_THAT(ParseToList("1.0 2.0, 3.0"), ElementsAre("1.0", "2.0", "3.0"));
  EXPECT_THAT(ParseToList("1.0, 2.0 3.0"), ElementsAre("1.0", "2.0", "3.0"));
}

TEST(ListParser, ParenthesesKeepAnItemTogether) {
  EXPECT_THAT(ParseToList("calc(1px + 2px) 3"), ElementsAre("calc(1px + 2px)", "3"));
  EXPECT_THAT(ParseToList("max(1, (2 + 3)),4"), ElementsAre("max(1, (2 + 3))", "4"));
  EXPECT_THAT(ParseToList("calc(1)calc(2)3"), ElementsAre("calc(1)", "calc(2)", "3"));
  EXPECT_THAT(ParseToList("calc(1 + 2"), ElementsAre("calc(1 + 2"));
  EXPECT_THAT(ParseToList("1) 2"), ElementsAre("1", ")", "2"));
}

// Items are CSS component values, which need no separator when they cannot be one token.
TEST(ListParser, ItemsThatTouch) {
  EXPECT_THAT(ParseToList("30 10-5"), ElementsAre("30", "10", "-5"));
  EXPECT_THAT(ParseToList("10px+5"), ElementsAre("10px", "+5"));
  EXPECT_THAT(ParseToList("1.5.5"), ElementsAre("1.5", ".5"));
  EXPECT_THAT(ParseToList("1e3-5"), ElementsAre("1e3", "-5"));
  EXPECT_THAT(ParseToList("10%5"), ElementsAre("10%", "5"));
  EXPECT_THAT(ParseToList("10--5"), ElementsAre("10--5"));
  EXPECT_THAT(ParseToList("10px-5"), ElementsAre("10px-5"));
}

TEST(ListParser, Comments) {
  EXPECT_THAT(ParseToList("1/* , */2 /**/"), ElementsAre("1", "2"));
  EXPECT_THAT(ParseToList("10 /* note"), ElementsAre("10"));
  EXPECT_THAT(ParseToList("10/*"), ElementsAre("10"));
  EXPECT_THAT(ParseToList("/* note"), ElementsAre());
  ExpectParseFailure("10, /* note", "Unexpected trailing comma", 2);
  EXPECT_THAT(ParseToList("calc(1px /* ) */ + 2px) 3"),
              ElementsAre("calc(1px /* ) */ + 2px)", "3"));
}

// A list can be longer than the number of component values that one CSS value may have.
TEST(ListParser, ItemLimit) {
  std::string list;
  for (size_t i = 0; i < ListParser::kMaximumItems; ++i) {
    list += "1 ";
  }
  EXPECT_THAT(ParseToList(list), testing::SizeIs(ListParser::kMaximumItems));
  ExpectParseFailure(list + "1", "List item limit exceeded", list.size());
}

TEST(ListParser, ItemWithTooManyParts) {
  std::string item = "calc(";
  for (size_t i = 0; i < ListParser::kMaximumItems; ++i) {
    item += "1 ";
  }
  ExpectParseFailure("5 " + item + ")", "List item is too complex", 2);
}

TEST(ListParser, CallbackStopsTheParse) {
  std::vector<std::string> items;
  const auto error =
      ListParser::Parse("1 2 3, , 4", [&](const css::ComponentValue&, std::string_view source) {
        items.emplace_back(source);
        return items.size() < 2;
      });
  EXPECT_THAT(error, testing::Eq(std::nullopt)) << "The error after the second item is not read";
  EXPECT_THAT(items, ElementsAre("1", "2"));
}

TEST(ListParser, InvalidSyntax) {
  // Specific error checks can be added here if desired, e.g.:
  // ExpectParseFailure(",", "Unexpected comma, expected list item", 0);
  ExpectParseFailure(",");         // Just a comma
  ExpectParseFailure(" , ");       // Just a comma with whitespace
  ExpectParseFailure(",item1");    // Leading comma
  ExpectParseFailure(" , item1");  // Leading comma with space
  ExpectParseFailure("item1,");    // Trailing comma
  ExpectParseFailure("item1 , ", "Unexpected trailing comma", 6);
  ExpectParseFailure("item1,item2,");     // Trailing comma after items
  ExpectParseFailure("item1,,item2");     // Double comma (empty item)
  ExpectParseFailure("item1 , , item2");  // Double comma with spaces
  ExpectParseFailure("item1, ,item2");    // Double comma with spaces
}

}  // namespace donner::svg::parser
