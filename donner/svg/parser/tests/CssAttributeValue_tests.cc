#include "donner/svg/parser/CssAttributeValue.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <limits>
#include <string_view>

#include "donner/base/tests/BaseTestUtils.h"
#include "donner/base/tests/ParseResultTestUtils.h"

namespace donner::svg::parser {

TEST(CssAttributeValue, Length) {
  const auto isNinePx = ParseResultIs(LengthIs(9.0, Lengthd::Unit::Px));
  EXPECT_THAT(ParseLengthAttributeValue(" 9px\n"), isNinePx);
  EXPECT_THAT(ParseLengthAttributeValue("/* a */ 9px /**/"), isNinePx);
  EXPECT_THAT(ParseLengthAttributeValue("9px/* open"), isNinePx);
  EXPECT_THAT(ParseLengthAttributeValue("9\\70 x/**/"), isNinePx);
  EXPECT_THAT(ParseLengthAttributeValue("/* ( */9px"), isNinePx);
  EXPECT_THAT(ParseLengthAttributeValue("/**/calc(4px + 5px)/**/"), isNinePx);
  EXPECT_THAT(ParseLengthAttributeValue("calc(4px - 5px)", /*minClamp=*/0.0),
              ParseResultIs(LengthIs(0.0, Lengthd::Unit::Px)));
}

/// @test CSS clamps a number out of range, with or without an escape.
TEST(CssAttributeValue, LengthOutOfRange) {
  constexpr double kMax = std::numeric_limits<double>::max();
  EXPECT_THAT(ParseLengthAttributeValue("1e400"),
              ParseResultIs(LengthIs(kMax, Lengthd::Unit::None)));
  EXPECT_THAT(ParseLengthAttributeValue(" -1e400px\n"),
              ParseResultIs(LengthIs(-kMax, Lengthd::Unit::Px)));
  EXPECT_THAT(ParseLengthAttributeValue("1e400\\px"),
              ParseResultIs(LengthIs(kMax, Lengthd::Unit::Px)));
  EXPECT_THAT(ParseLengthAttributeValue("/**/1e400%/**/"),
              ParseResultIs(LengthIs(kMax, Lengthd::Unit::Percent)));

  for (const std::string_view value :
       {"1e400 px", "1e400px 2px", "1e400,", "1e400foo", "1e400/**/px", "1 px", "1px 2px", "1px,",
        "10foo", "", " ", "--1", "1e", "+ 1", "1px/**/2", "1.", "#1", "auto"}) {
    EXPECT_TRUE(ParseLengthAttributeValue(value).hasError()) << value;
  }
}

/// @test Errors point into the attribute, after the white space and comments before the value.
TEST(CssAttributeValue, LengthErrorPosition) {
  EXPECT_THAT(ParseLengthAttributeValue("10 20"), ParseErrorPos(0, 2));
  EXPECT_THAT(ParseLengthAttributeValue("/**/10 20"), ParseErrorPos(0, 6));
  EXPECT_THAT(ParseLengthAttributeValue(" 10/**/px"), ParseErrorPos(0, 3));
  EXPECT_THAT(ParseLengthAttributeValue(" /**/bad"), ParseErrorPos(0, 5));
}

TEST(CssAttributeValue, Keyword) {
  EXPECT_TRUE(IsKeyword(" auto\t", "auto"));
  EXPECT_TRUE(IsKeyword("/* a */auto/**/", "auto"));
  EXPECT_TRUE(IsKeyword("\\61uto", "auto"));

  EXPECT_FALSE(IsKeyword("au/**/to", "auto"));
  EXPECT_FALSE(IsKeyword("auto auto", "auto"));
  EXPECT_FALSE(IsKeyword("Auto", "auto"));
  EXPECT_FALSE(IsKeyword("", "auto"));
}

}  // namespace donner::svg::parser
