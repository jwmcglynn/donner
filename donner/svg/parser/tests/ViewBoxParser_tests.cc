#include "donner/svg/parser/ViewBoxParser.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include "donner/base/tests/BaseTestUtils.h"
#include "donner/base/tests/ParseResultTestUtils.h"

namespace donner::svg::parser {

TEST(ViewBoxParser, Empty) {
  EXPECT_THAT(ViewBoxParser::Parse(""),
              ParseErrorIs("Failed to parse number: Unexpected end of string"));
}

TEST(ViewBoxParser, Valid) {
  EXPECT_THAT(ViewBoxParser::Parse("0 0 1 1"), ParseResultIs(Box2d({0, 0}, {1, 1})));
  EXPECT_THAT(ViewBoxParser::Parse("-100 -95 1 3"), ParseResultIs(Box2d({-100, -95}, {-99, -92})));
  EXPECT_THAT(ViewBoxParser::Parse(".5 1.5 1 2.5"), ParseResultIs(Box2d({0.5, 1.5}, {1.5, 4})));

  // width/height of 0,0 is valid, but should be handled by caller.
  EXPECT_THAT(ViewBoxParser::Parse("0 0 0 0"), ParseResultIs(Box2d({0, 0}, {0, 0})));
}

TEST(ViewBoxParser, Commas) {
  // One comma, with spaces -> OK.
  EXPECT_THAT(ViewBoxParser::Parse("0,0,1,1"), ParseResultIs(Box2d({0, 0}, {1, 1})));
  EXPECT_THAT(ViewBoxParser::Parse("0 , 0,  1  ,1"), ParseResultIs(Box2d({0, 0}, {1, 1})));

  // Two commas -> error.
  EXPECT_THAT(ViewBoxParser::Parse("0,,0 1 1"),
              ParseErrorIs("Failed to parse number: Unexpected character"));
}

TEST(ViewBoxParser, SurroundingWhitespace) {
  const auto isUnitBox = ParseResultIs(Box2d({0, 0}, {1, 1}));
  EXPECT_THAT(ViewBoxParser::Parse(" 0 0 1 1"), isUnitBox);
  EXPECT_THAT(ViewBoxParser::Parse("0 0 1 1 "), isUnitBox);
  EXPECT_THAT(ViewBoxParser::Parse("\t\r\n 0 0 1 1\n\t "), isUnitBox);

  EXPECT_THAT(ViewBoxParser::Parse(" "),
              ParseErrorIs("Failed to parse number: Unexpected end of string"));
  EXPECT_THAT(ViewBoxParser::Parse(",0 0 1 1"),
              ParseErrorIs("Failed to parse number: Unexpected character"));
  EXPECT_THAT(ViewBoxParser::Parse("0 0 1 1 ,"), ParseErrorIs("Expected end of string"));
  // Vertical tab is not CSS white space.
  EXPECT_THAT(ViewBoxParser::Parse("0 0 1 1\v"), ParseErrorIs("Expected end of string"));
}

TEST(ViewBoxParser, Comments) {
  const auto isUnitBox = ParseResultIs(Box2d({0, 0}, {1, 1}));
  EXPECT_THAT(ViewBoxParser::Parse("/* a */0/**/0/* , */1,/**/1/**/"), isUnitBox);
  EXPECT_THAT(ViewBoxParser::Parse("0 0 1 1 /* open"), isUnitBox);
  EXPECT_THAT(ViewBoxParser::Parse("0 0 1 1 /*/ 2 */"), isUnitBox);
  EXPECT_THAT(ViewBoxParser::Parse("0 0 1 1 / 2"), ParseErrorIs("Expected end of string"));
  // Offsets count the comment.
  EXPECT_THAT(ViewBoxParser::Parse("/**/0 0 1 1 more"), ParseErrorRange(11, 12));
}

TEST(ViewBoxParser, ExtraData) {
  EXPECT_THAT(ViewBoxParser::Parse("0 0 1 1 more"), ParseErrorIs("Expected end of string"));
}

TEST(ViewBoxParser, InvalidSize) {
  EXPECT_THAT(ViewBoxParser::Parse("0 0 -1 -1"),
              ParseErrorIs("Width and height should be positive"));
}

// ---------------------------------------------------------------------------
// Range-accuracy tests: verify that error SourceRanges cover the right span.
// ---------------------------------------------------------------------------

TEST(ViewBoxParser, RangeExtraData) {
  // The range starts where the fourth number ends.
  EXPECT_THAT(ViewBoxParser::Parse("0 0 1 1 more"), ParseErrorRange(7, 8));
  EXPECT_THAT(ViewBoxParser::Parse(" 0 0 1 1 more "), ParseErrorRange(8, 9));
}

}  // namespace donner::svg::parser
