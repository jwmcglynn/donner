#include "donner/css/parser/CssMathParser.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <cmath>
#include <limits>
#include <numbers>
#include <string>

#include "donner/base/tests/ParseResultTestUtils.h"
#include "donner/css/parser/ColorParser.h"
#include "donner/css/parser/ValueParser.h"

namespace donner::css::parser {

namespace {

using ::testing::DoubleEq;
using ::testing::DoubleNear;

css::ComponentValue ParseOne(std::string_view input) {
  auto values = ValueParser::Parse(input);
  EXPECT_FALSE(values.empty()) << "Input produced no component values: " << input;
  return std::move(values.front());
}

TEST(CssMathParserTest, ConstantFoldingAndArithmetic) {
  auto len = ParseMathLength(ParseOne("calc(10px + 2 * 5px)"), /*allowPercentage=*/true);
  ASSERT_THAT(len, NoParseError());
  EXPECT_FALSE(len.result().hasMathExpr());
  EXPECT_EQ(len.result().unit, LengthUnit::Px);
  EXPECT_THAT(len.result().value, DoubleNear(20.0, 1e-9));

  // Nested calc() and parentheses.
  auto nested = ParseMathLength(ParseOne("calc((1in - 16px) / 2 + calc(10px))"), true);
  ASSERT_THAT(nested, NoParseError());
  EXPECT_THAT(nested.result().value, DoubleNear(50.0, 1e-9));

  // Compound dimension algebra: length * length / length -> length.
  auto compound = ParseMathLength(ParseOne("calc(10px * 20px / 5px)"), true);
  ASSERT_THAT(compound, NoParseError());
  EXPECT_THAT(compound.result().value, DoubleNear(40.0, 1e-9));
}

TEST(CssMathParserTest, DimensionDivisionYieldsNumber) {
  // calc(1lh / 24px) -> <number> (deferred on FontMetrics).
  auto num = ParseMathNumber(ParseOne("calc(1lh / 24px)"));
  ASSERT_THAT(num, NoParseError());
  EXPECT_FALSE(num.result().isConstant());

  FontMetrics metrics;
  metrics.fontSize = 16.0;
  metrics.lhPx = 20.0;
  EXPECT_THAT(num.result().evaluate(Box2d(), metrics), DoubleNear(20.0 / 24.0, 1e-9));

  // Constant length / length -> constant <number>.
  auto constRatio = ParseMathNumber(ParseOne("calc(1in / 24px)"));
  ASSERT_THAT(constRatio, NoParseError());
  EXPECT_TRUE(constRatio.result().isConstant());
  EXPECT_THAT(constRatio.result().constantValue, DoubleNear(4.0, 1e-9));
}

TEST(CssMathParserTest, OpticalPillFormulas) {
  FontMetrics metrics;
  metrics.fontSize = 16.0;
  metrics.capUnitInEm = 0.714;
  metrics.lhPx = 20.0;
  const Box2d viewBox(Vector2d::Zero(), Vector2d(200.0, 100.0));

  auto radius = ParseMathLength(ParseOne("calc(8px + 0.5lh)"), true);
  ASSERT_THAT(radius, NoParseError());
  EXPECT_THAT(radius.result().toPixels(viewBox, metrics), DoubleNear(18.0, 1e-9));

  auto gapRhs = ParseMathLength(ParseOne("max(8px, 16px - (1lh - 1cap) / 2)"), true);
  ASSERT_THAT(gapRhs, NoParseError());
  EXPECT_THAT(gapRhs.result().toPixels(viewBox, metrics),
              DoubleNear(16.0 - (20.0 - 16.0 * 0.714) / 2.0, 1e-9));

  auto gapLhs = ParseMathLength(ParseOne("max(12px, 16px - (1lh - 1cap) / 2)"), true);
  ASSERT_THAT(gapLhs, NoParseError());
  EXPECT_THAT(gapLhs.result().toPixels(viewBox, metrics), DoubleNear(12.0, 1e-9));

  auto textEnd = ParseMathLength(ParseOne("calc(16px + 18px * (1 - pi / 4))"), true);
  ASSERT_THAT(textEnd, NoParseError());
  EXPECT_THAT(textEnd.result().value,
              DoubleNear(16.0 + 18.0 * (1.0 - std::numbers::pi / 4.0), 1e-9));
}

TEST(CssMathParserTest, AllTwentyFunctionsAndFiveConstants) {
  // min, max, clamp (including none bounds).
  EXPECT_THAT(ParseMathNumber(ParseOne("min(5, 2, 8)")).result().constantValue, DoubleEq(2.0));
  EXPECT_THAT(ParseMathNumber(ParseOne("max(5, 2, 8)")).result().constantValue, DoubleEq(8.0));
  EXPECT_THAT(ParseMathNumber(ParseOne("clamp(1, 5, 3)")).result().constantValue, DoubleEq(3.0));
  EXPECT_THAT(ParseMathNumber(ParseOne("clamp(none, 5, 3)")).result().constantValue, DoubleEq(3.0));
  EXPECT_THAT(ParseMathNumber(ParseOne("clamp(4, 2, none)")).result().constantValue, DoubleEq(4.0));
  EXPECT_THAT(ParseMathNumber(ParseOne("clamp(none, 2, none)")).result().constantValue,
              DoubleEq(2.0));

  // round, mod, rem.
  EXPECT_THAT(ParseMathNumber(ParseOne("round(2.5)")).result().constantValue, DoubleEq(3.0));
  EXPECT_THAT(ParseMathNumber(ParseOne("round(nearest, -2.5, 1)")).result().constantValue,
              DoubleEq(-2.0));
  EXPECT_THAT(ParseMathNumber(ParseOne("round(up, 1.1, 2)")).result().constantValue, DoubleEq(2.0));
  EXPECT_THAT(ParseMathNumber(ParseOne("round(down, -1.1, 2)")).result().constantValue,
              DoubleEq(-2.0));
  EXPECT_THAT(ParseMathNumber(ParseOne("round(to-zero, -3.9, 2)")).result().constantValue,
              DoubleEq(-2.0));
  EXPECT_THAT(ParseMathNumber(ParseOne("mod(-10, 3)")).result().constantValue, DoubleEq(2.0));
  EXPECT_THAT(ParseMathNumber(ParseOne("rem(-10, 3)")).result().constantValue, DoubleEq(-1.0));

  // Trigonometric functions.
  EXPECT_THAT(ParseMathNumber(ParseOne("sin(90deg)")).result().constantValue,
              DoubleNear(1.0, 1e-12));
  EXPECT_THAT(ParseMathNumber(ParseOne("cos(0.5turn)")).result().constantValue,
              DoubleNear(-1.0, 1e-12));
  EXPECT_THAT(ParseMathNumber(ParseOne("tan(45deg)")).result().constantValue,
              DoubleNear(1.0, 1e-12));
  EXPECT_THAT(ParseMathAngleRadians(ParseOne("asin(1)")).result().constantValue,
              DoubleNear(std::numbers::pi / 2.0, 1e-12));
  EXPECT_THAT(ParseMathAngleRadians(ParseOne("acos(0)")).result().constantValue,
              DoubleNear(std::numbers::pi / 2.0, 1e-12));
  EXPECT_THAT(ParseMathAngleRadians(ParseOne("atan(1)")).result().constantValue,
              DoubleNear(std::numbers::pi / 4.0, 1e-12));
  EXPECT_THAT(ParseMathAngleRadians(ParseOne("atan2(10px, 10px)")).result().constantValue,
              DoubleNear(std::numbers::pi / 4.0, 1e-12));

  // Exponential & sign functions.
  EXPECT_THAT(ParseMathNumber(ParseOne("pow(2, 10)")).result().constantValue, DoubleEq(1024.0));
  EXPECT_THAT(ParseMathNumber(ParseOne("sqrt(81)")).result().constantValue, DoubleEq(9.0));
  EXPECT_THAT(ParseMathLength(ParseOne("hypot(3px, 4px)"), true).result().value,
              DoubleNear(5.0, 1e-12));
  EXPECT_THAT(ParseMathNumber(ParseOne("log(e)")).result().constantValue, DoubleNear(1.0, 1e-12));
  EXPECT_THAT(ParseMathNumber(ParseOne("log(8, 2)")).result().constantValue,
              DoubleNear(3.0, 1e-12));
  EXPECT_THAT(ParseMathNumber(ParseOne("exp(0)")).result().constantValue, DoubleNear(1.0, 1e-12));
  EXPECT_THAT(ParseMathLength(ParseOne("abs(-12px)"), true).result().value, DoubleEq(12.0));
  EXPECT_THAT(ParseMathNumber(ParseOne("sign(-12px)")).result().constantValue, DoubleEq(-1.0));

  // All 5 constants: e, pi, infinity, -infinity, NaN (case-insensitive).
  EXPECT_THAT(ParseMathNumber(ParseOne("calc(E)")).result().constantValue,
              DoubleNear(std::numbers::e, 1e-12));
  EXPECT_THAT(ParseMathNumber(ParseOne("calc(PI)")).result().constantValue,
              DoubleNear(std::numbers::pi, 1e-12));
  EXPECT_THAT(ParseMathNumber(ParseOne("calc(1 / infinity)")).result().constantValue,
              DoubleEq(0.0));
  EXPECT_THAT(ParseMathNumber(ParseOne("calc(1 / -infinity)")).result().constantValue,
              DoubleEq(0.0));
  EXPECT_THAT(ParseMathNumber(ParseOne("calc(NaN + 5)")).result().constantValue, DoubleEq(0.0));
}

TEST(CssMathParserTest, RejectsInvalidSyntaxWhitespaceAndTypes) {
  // Whitespace rules around + and -.
  EXPECT_THAT(ParseMathLength(ParseOne("calc(10px+5px)"), true), ParseErrorIs(testing::_));
  EXPECT_THAT(ParseMathLength(ParseOne("calc(10px+ 5px)"), true), ParseErrorIs(testing::_));
  EXPECT_THAT(ParseMathLength(ParseOne("calc(10px +5px)"), true), ParseErrorIs(testing::_));
  EXPECT_THAT(ParseMathLength(ParseOne("calc(10px -5px)"), true), ParseErrorIs(testing::_));
  EXPECT_THAT(ParseMathLength(ParseOne("calc(10px-5px)"), true), ParseErrorIs(testing::_));

  // Unitless zero inside math functions is <number>, not <length>.
  EXPECT_THAT(ParseMathLength(ParseOne("calc(0)"), true, /*allowNumber=*/false),
              ParseErrorIs(testing::_));
  EXPECT_THAT(ParseMathLength(ParseOne("calc(0 + 5px)"), true, /*allowNumber=*/true),
              ParseErrorIs(testing::_));
  EXPECT_THAT(ParseMathLength(ParseOne("max(0, 5px)"), true, /*allowNumber=*/true),
              ParseErrorIs(testing::_));

  // Incompatible dimensions.
  EXPECT_THAT(ParseMathLength(ParseOne("calc(10px + 5deg)"), true), ParseErrorIs(testing::_));
  EXPECT_THAT(ParseMathLength(ParseOne("calc(10px * 2px)"), true), ParseErrorIs(testing::_));
  EXPECT_THAT(ParseMathLength(ParseOne("calc(50% + 10px)"), /*allowPercentage=*/false),
              ParseErrorIs(testing::_));
  EXPECT_THAT(ParseMathNumber(ParseOne("calc(10px)")), ParseErrorIs(testing::_));
  EXPECT_THAT(ParseMathAngleRadians(ParseOne("calc(0)")), ParseErrorIs(testing::_));

  // -e, -pi, -nan are unknown idents per CSS Values 4.
  EXPECT_THAT(ParseMathNumber(ParseOne("calc(-e)")), ParseErrorIs(testing::_));
  EXPECT_THAT(ParseMathNumber(ParseOne("calc(-pi)")), ParseErrorIs(testing::_));
  EXPECT_THAT(ParseMathNumber(ParseOne("calc(-nan)")), ParseErrorIs(testing::_));

  // round() with non-number and omitted B fails.
  EXPECT_THAT(ParseMathLength(ParseOne("round(10px)"), true), ParseErrorIs(testing::_));

  // Percentages are rejected when PercentContext::Disallowed, even if they cancel out.
  EXPECT_THAT(ParseMathLength(ParseOne("calc(50% / 50% * 10px)"), /*allowPercentage=*/false),
              ParseErrorIs(testing::_));
  EXPECT_THAT(ParseMathNumber(ParseOne("calc(50% / 50%)")), ParseErrorIs(testing::_));
  EXPECT_THAT(ParseMathAngleRadians(ParseOne("atan2(50%, 50%)")), ParseErrorIs(testing::_));

  // Nesting depth limit fails closed.
  std::string deep = "calc(";
  for (int i = 0; i < 70; ++i) {
    deep += "(";
  }
  deep += "1px";
  for (int i = 0; i < 70; ++i) {
    deep += ")";
  }
  deep += ")";
  EXPECT_THAT(ParseMathLength(ParseOne(deep), true), ParseErrorIs(testing::_));
}

TEST(CssMathParserTest, AnglesAreCanonicalizedToDegrees) {
  const auto constant = [](const ParseResult<CssMathScalar>& parsed) {
    EXPECT_THAT(parsed, NoParseError());
    return parsed.hasResult() ? parsed.result().constantValue
                              : std::numeric_limits<double>::quiet_NaN();
  };
  const auto degrees = [&](std::string_view css) {
    return constant(ParseMathAngleDegrees(ParseOne(css)));
  };
  EXPECT_EQ(degrees("calc(60deg * 2)"), 120.0);
  EXPECT_EQ(degrees("calc(100grad + 0.25turn)"), 180.0);
  EXPECT_EQ(degrees("mod(-90deg, 1turn)"), 270.0);
  EXPECT_THAT(degrees("calc(pi * 1rad)"), DoubleNear(180.0, 1e-12));
  EXPECT_THAT(degrees("atan(1)"), DoubleNear(45.0, 1e-12));
  EXPECT_THAT(constant(ParseMathAngleRadians(ParseOne("calc(60deg * 2)"))),
              DoubleNear(std::numbers::pi * 2.0 / 3.0, 1e-12));

  // An angle operand is in degrees, a number operand in radians.
  EXPECT_THAT(constant(ParseMathNumber(ParseOne("sin(asin(0.5))"))), DoubleNear(0.5, 1e-12));
  EXPECT_THAT(constant(ParseMathNumber(ParseOne("sin(pi / 2)"))), DoubleNear(1.0, 1e-12));
}

TEST(CssMathParserTest, ColorParserSupportsMathFunctions) {
  auto rgb = ColorParser::ParseString("rgb(calc(100 + 55), max(0, 20), calc(255 / 5))");
  ASSERT_THAT(rgb, NoParseError());
  EXPECT_EQ(rgb.result(), Color(RGBA(155, 20, 51, 255)));

  auto hsl = ColorParser::ParseString("hsl(calc(60deg * 2) 100% 50% / calc(25% * 2))");
  ASSERT_THAT(hsl, NoParseError());
  EXPECT_THAT(hsl.result().asRGBA(), testing::Eq(RGBA(0, 255, 0, 128)));
}

TEST(CssMathParserTest, DeferredLengthSerializationRoundTrips) {
  const Box2d viewBox(Vector2d(0.0, 0.0), Vector2d(200.0, 100.0));
  FontMetrics metrics = FontMetrics::DefaultsWithFontSize(20.0);
  metrics.rootFontSize = 16.0;

  constexpr std::string_view kExpressions[] = {
      "calc(1em + 2px)",       "calc((1em + 2px) * 3)",  "calc(100% - (2em - 4px))",
      "calc(10em / (2 * 5))",  "max(1em, 12px)",         "clamp(8px, 50%, 2rem)",
      "round(up, 1.5em, 4px)", "calc(1em * sin(45deg))", "calc(1em * sin(1))",
  };

  for (const std::string_view expr : kExpressions) {
    auto parsed = ParseMathLength(ParseOne(expr), /*allowPercentage=*/true);
    ASSERT_THAT(parsed, NoParseError()) << "expr=" << expr;
    ASSERT_TRUE(parsed.result().hasMathExpr()) << "expr=" << expr;

    const RcString serialized = parsed.result().toRcString();
    auto reparsed = ParseMathLength(ParseOne(serialized), /*allowPercentage=*/true);
    ASSERT_THAT(reparsed, NoParseError()) << "expr=" << expr << " serialized=" << serialized;

    EXPECT_NEAR(reparsed.result().toPixels(viewBox, metrics, LengthExtent::X),
                parsed.result().toPixels(viewBox, metrics, LengthExtent::X), 1e-4)
        << "expr=" << expr << " serialized=" << serialized;
  }

  // Bound declaring lengths must serialize with px units so reparsing preserves type.
  auto parsed = ParseMathLength(ParseOne("calc(1em + 2ex)"), /*allowPercentage=*/true);
  ASSERT_THAT(parsed, NoParseError());
  auto bound = parsed.result().mathExpr->bindDeclaringLengths(20.0, 16.0);
  const RcString boundCss = bound->toCssText();
  EXPECT_EQ(boundCss, "calc(20px + 2ex)");
  auto reparsedBound = ParseMathLength(ParseOne(boundCss), /*allowPercentage=*/true);
  ASSERT_THAT(reparsedBound, NoParseError()) << "boundCss=" << boundCss;
  EXPECT_NEAR(reparsedBound.result().toPixels(viewBox, metrics, LengthExtent::X),
              bound->evaluate(viewBox, metrics, LengthExtent::X), 1e-4);
}

}  // namespace

}  // namespace donner::css::parser
