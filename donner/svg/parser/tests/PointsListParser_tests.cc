#include "donner/svg/parser/PointsListParser.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include "donner/base/tests/BaseTestUtils.h"
#include "donner/base/tests/ParseResultTestUtils.h"

using testing::AllOf;
using testing::ElementsAre;

namespace donner::svg::parser {

TEST(PointsListParser, Empty) {
  ParseResult<std::vector<Vector2d>> result = PointsListParser::Parse("");
  EXPECT_TRUE(result.hasResult());
  EXPECT_FALSE(result.hasError());

  EXPECT_TRUE(result.result().empty());
}

TEST(PointsListParser, OnePoint) {
  EXPECT_THAT(PointsListParser::Parse("0 0"), NoParseError());
  EXPECT_THAT(PointsListParser::Parse("0,0"), NoParseError());
  EXPECT_THAT(PointsListParser::Parse("0\n,\t0"), NoParseError());

  {
    ParseResult<std::vector<Vector2d>> result = PointsListParser::Parse("1.2 -5");
    ASSERT_THAT(result, NoParseError());
    EXPECT_THAT(result.result(), ElementsAre(Vector2d(1.2, -5)));
  }

  {
    ParseResult<std::vector<Vector2d>> result = PointsListParser::Parse("0 1e2");
    ASSERT_THAT(result, NoParseError());
  }
}

TEST(PointsListParser, NoSpaces) {
  ParseResult<std::vector<Vector2d>> result = PointsListParser::Parse("-1-2-3-4-5-6");
  ASSERT_THAT(result, NoParseError());
  EXPECT_THAT(result.result(), ElementsAre(Vector2d(-1, -2), Vector2d(-3, -4), Vector2d(-5, -6)));
}

TEST(PointsListParser, SurroundingWhitespace) {
  ParseResult<std::vector<Vector2d>> result = PointsListParser::Parse("\n 1 2 3,4 \t\n");
  EXPECT_THAT(result, NoParseError());
  EXPECT_THAT(result.result(), ElementsAre(Vector2d(1, 2), Vector2d(3, 4)));

  // A trailing comma is still an error, after the points before it.
  result = PointsListParser::Parse("1 2 , ");
  EXPECT_TRUE(result.hasError());
  EXPECT_THAT(result.result(), ElementsAre(Vector2d(1, 2)));
}

TEST(PointsListParser, ParseErrors) {
  // Comma before a command is a parse error.
  {
    ParseResult<std::vector<Vector2d>> result = PointsListParser::Parse("0,0,");
    EXPECT_THAT(result, ParseResultAndError(
                            ElementsAre(Vector2d::Zero()),
                            ParseErrorIs("Failed to parse number: Unexpected end of string")));
  }

  {
    ParseResult<std::vector<Vector2d>> result = PointsListParser::Parse("1 2,3,,4");
    EXPECT_THAT(result,
                ParseResultAndError(ElementsAre(Vector2d(1, 2)),
                                    ParseErrorIs("Failed to parse number: Unexpected character")));
  }

  {
    ParseResult<std::vector<Vector2d>> result = PointsListParser::Parse("1 2,4,5,3e3");
    EXPECT_THAT(result, ParseResultAndError(
                            ElementsAre(Vector2d(1, 2), Vector2d(4, 5)),
                            // TODO: This doesn't seem like the best parse error
                            ParseErrorIs("Failed to parse number: Unexpected end of string")));
  }

  // Unexpected tokens.
  EXPECT_THAT(PointsListParser::Parse("b"),
              ParseErrorIs("Failed to parse number: Unexpected character"));
}

TEST(PointsListParser, AttributeWithMathFunctions) {
  const auto arePoints = ParseResultIs(ElementsAre(Vector2d(0, 0), Vector2d(8, 0), Vector2d(8, 8)));
  EXPECT_THAT(PointsListParser::ParseAttribute("0 0 8 0 8 8"), arePoints);
  EXPECT_THAT(PointsListParser::ParseAttribute("0 0 calc(4 + 4) 0 8 8"), arePoints);
  EXPECT_THAT(PointsListParser::ParseAttribute("0 0,CALC(4 + 4),0 8 max(8, 2)"), arePoints);
  EXPECT_THAT(PointsListParser::ParseAttribute("/* ( */0/**/0 calc(4 /* ) */ + 4)/**/0 8 8"),
              arePoints);
  // The end of the attribute closes the comment and the function.
  EXPECT_THAT(PointsListParser::ParseAttribute("0 0 8 0 8 calc(4 + 4 /* x"), arePoints);
  // A function needs no separator before the next coordinate.
  EXPECT_THAT(PointsListParser::ParseAttribute("0 0calc(8)0calc(8)calc(8)").hasError(),
              testing::IsTrue())
      << "`0calc` is a number with a unit";
  EXPECT_THAT(PointsListParser::ParseAttribute("0 0 calc(8)0 calc(8)calc(8)"), arePoints);
}

TEST(PointsListParser, AttributeWithInvalidMathFunctions) {
  const auto isFirstPoint = ElementsAre(Vector2d(1, 2));
  EXPECT_THAT(PointsListParser::ParseAttribute("1 2 calc(3px) 4"),
              ParseResultAndError(
                  isFirstPoint, ParseErrorIs("CSS math expression does not resolve to a number")));
  EXPECT_THAT(PointsListParser::ParseAttribute("1 2 3calc(4) 5"),
              ParseResultAndError(isFirstPoint,
                                  ParseErrorIs("Failed to parse number: Unexpected character")));
  EXPECT_THAT(PointsListParser::ParseAttribute("1 2 3.calc(4) 5"),
              ParseResultAndError(isFirstPoint, testing::_));
  EXPECT_THAT(PointsListParser::ParseAttribute("1 2 calc(3)"),
              ParseResultAndError(isFirstPoint, testing::_));
  EXPECT_THAT(PointsListParser::ParseAttribute("1 2 calc(3/**/+ 4) 5"),
              ParseResultAndError(isFirstPoint, testing::_));
  // `Parse` reads plain numbers only.
  EXPECT_THAT(PointsListParser::Parse("1 2 calc(3) 4"),
              ParseResultAndError(isFirstPoint, testing::_));
}

}  // namespace donner::svg::parser
