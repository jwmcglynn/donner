#include "donner/svg/parser/CssNumberParser.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <limits>
#include <string>

#include "donner/base/tests/BaseTestUtils.h"
#include "donner/base/tests/ParseResultTestUtils.h"

using testing::DoubleEq;

namespace donner::svg::parser {

TEST(CssNumberParser, Number) {
  EXPECT_THAT(ParseNumberAttributeValue("30"), ParseResultIs(DoubleEq(30.0)));
  EXPECT_THAT(ParseNumberAttributeValue(" /* a */-3e1/**/"), ParseResultIs(DoubleEq(-30.0)));
  EXPECT_THAT(ParseNumberAttributeValue("calc(10 + 20)"), ParseResultIs(DoubleEq(30.0)));
  EXPECT_THAT(ParseNumberAttributeValue("/**/ c\\61lc(10 /* ) */ + 20) /**/"),
              ParseResultIs(DoubleEq(30.0)));
  EXPECT_THAT(ParseNumberAttributeValue("max(10, min(30, 40))"), ParseResultIs(DoubleEq(30.0)));
  // The end of the attribute closes the function, see
  // https://www.w3.org/TR/css-syntax-3/#consume-function.
  EXPECT_THAT(ParseNumberAttributeValue("calc(10 + 20"), ParseResultIs(DoubleEq(30.0)));
  EXPECT_THAT(ParseNumberAttributeValue("calc(10 + 20 /* x"), ParseResultIs(DoubleEq(30.0)));
}

/// @test Only the result of a math function is clamped. The caller rejects a literal.
/// See https://www.w3.org/TR/css-values-4/#calc-range.
TEST(CssNumberParser, NumberRange) {
  EXPECT_THAT(ParseNumberAttributeValue("calc(10 - 20)", /*minClamp=*/0.0),
              ParseResultIs(DoubleEq(0.0)));
  EXPECT_THAT(ParseNumberAttributeValue("-10", /*minClamp=*/0.0), ParseResultIs(DoubleEq(-10.0)));
  EXPECT_THAT(ParseNumberAttributeValue("calc(infinity)"),
              ParseResultIs(DoubleEq(std::numeric_limits<double>::max())));
  EXPECT_THAT(ParseNumberAttributeValue("calc(NaN)"), ParseResultIs(DoubleEq(0.0)));
}

TEST(CssNumberParser, NumberErrors) {
  EXPECT_THAT(ParseNumberAttributeValue(""),
              ParseErrorIs("Failed to parse number: Unexpected end of string"));
  EXPECT_THAT(ParseNumberAttributeValue("10 20"),
              ParseErrorIs("Unexpected data at end of attribute"));
  EXPECT_THAT(ParseNumberAttributeValue("calc(1) 2"),
              ParseErrorIs("Unexpected data at end of attribute"));
  EXPECT_THAT(ParseNumberAttributeValue("calc(1px)"),
              ParseErrorIs("CSS math expression does not resolve to a number"));
  EXPECT_THAT(ParseNumberAttributeValue("calc(1em / 1px)"),
              ParseErrorIs("Math function in this attribute cannot depend on the font"));
  // A comment is not white space, which the operator needs on both sides.
  EXPECT_THAT(ParseNumberAttributeValue("calc(10/**/+ 20)").hasError(), testing::IsTrue());
  // One token with the unit `calc`, and a function that is not a math function.
  EXPECT_THAT(ParseNumberAttributeValue("5calc(3)").hasError(), testing::IsTrue());
  EXPECT_THAT(ParseNumberAttributeValue("var(3)").hasError(), testing::IsTrue());
}

/// @test Errors point into the attribute, after the white space and comments before the value.
TEST(CssNumberParser, ErrorPosition) {
  EXPECT_THAT(ParseNumberAttributeValue(" /**/bad"), ParseErrorPos(0, 5));
  EXPECT_THAT(ParseNumberAttributeValue("  calc(1) 2"), ParseErrorPos(0, 9));
  EXPECT_THAT(ParseFractionAttributeValue(" /**/bad"), ParseErrorPos(0, 5));
  EXPECT_THAT(ParseFractionAttributeValue("  50% 2"), ParseErrorPos(0, 5));
}

TEST(CssNumberParser, Fraction) {
  EXPECT_THAT(ParseFractionAttributeValue(" .25/**/"), ParseResultIs(DoubleEq(0.25)));
  EXPECT_THAT(ParseFractionAttributeValue("50%"), ParseResultIs(DoubleEq(0.5)));
  EXPECT_THAT(ParseFractionAttributeValue("150%"), ParseResultIs(DoubleEq(1.0)));
  EXPECT_THAT(ParseFractionAttributeValue("-1"), ParseResultIs(DoubleEq(0.0)));
  EXPECT_THAT(ParseFractionAttributeValue("calc(20% + 30%)"), ParseResultIs(DoubleEq(0.5)));
  EXPECT_THAT(ParseFractionAttributeValue("calc(1 / 4)"), ParseResultIs(DoubleEq(0.25)));
  EXPECT_THAT(ParseFractionAttributeValue("calc(90% + 30%)"), ParseResultIs(DoubleEq(1.0)));
  EXPECT_THAT(ParseFractionAttributeValue("calc(20% - 30%)"), ParseResultIs(DoubleEq(0.0)));

  // `<number> | <percentage>` does not allow a sum of the two.
  EXPECT_THAT(ParseFractionAttributeValue("calc(20% + 0.3)").hasError(), testing::IsTrue());
  EXPECT_THAT(ParseFractionAttributeValue("5px").hasError(), testing::IsTrue());
}

}  // namespace donner::svg::parser
