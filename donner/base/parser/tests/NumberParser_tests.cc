#include "donner/base/parser/NumberParser.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <random>
#include <string>
#include <string_view>

#include "donner/base/MathUtils.h"
#include "donner/base/tests/ParseResultTestUtils.h"

using testing::HasSubstr;

namespace donner::parser {

using Result = NumberParser::Result;

[[maybe_unused]] static bool operator==(const Result& lhs, const Result& rhs) {
  return NearEquals(lhs.number, rhs.number) && lhs.consumedChars == rhs.consumedChars;
}

[[maybe_unused]] static void PrintTo(const Result& result, std::ostream* os) {
  *os << "(" << result.number << ", consumed: " << result.consumedChars << ")";
}

/// Matches a double within one unit in the last place of \p expected.
MATCHER_P(WithinOneUlpOf, expected, "is within one ULP of " + testing::PrintToString(expected)) {
  const double ulp = std::abs(std::nextafter(expected, HUGE_VAL) - expected);
  *result_listener << "differs by " << std::abs(arg - expected) << ", one ULP is " << ulp;
  return std::abs(arg - expected) <= ulp;
}

TEST(NumberParser, TestHelpers) {
  NumberParser::Result result;
  result.consumedChars = 1;
  result.number = 2.0;

  EXPECT_EQ(testing::PrintToString(result), "(2, consumed: 1)");

  NumberParser::Result other;
  other.consumedChars = 1;
  other.number = 2.0;
  EXPECT_EQ(result, other);

  other.consumedChars = 2;
  EXPECT_NE(result, other);

  other.consumedChars = 1;
  other.number = -2.0;
  EXPECT_NE(result, other);
}

TEST(NumberParser, Empty) {
  EXPECT_THAT(NumberParser::Parse(""), ParseErrorIs(HasSubstr("Unexpected end of string")));
}

TEST(NumberParser, Integers) {
  EXPECT_THAT(NumberParser::Parse("0"), ParseResultIs(Result{0.0, 1}));
  EXPECT_THAT(NumberParser::Parse("1"), ParseResultIs(Result{1.0, 1}));
  EXPECT_THAT(NumberParser::Parse("4294967295"), ParseResultIs(Result{4294967295.0, 10}));
  // UINT32_MAX + 1
  EXPECT_THAT(NumberParser::Parse("4294967296"), ParseResultIs(Result{4294967296.0, 10}));
}

TEST(NumberParser, Signs) {
  EXPECT_THAT(NumberParser::Parse("+0"), ParseResultIs(Result{0.0, 2}));
  EXPECT_THAT(NumberParser::Parse("-0"), ParseResultIs(Result{0.0, 2}));
  EXPECT_THAT(NumberParser::Parse("+-0"), ParseErrorIs(HasSubstr("Invalid sign")));
  EXPECT_THAT(NumberParser::Parse("-+0"), ParseErrorIs(HasSubstr("Invalid sign")));
  EXPECT_THAT(NumberParser::Parse("+"), ParseErrorIs(HasSubstr("Unexpected character")));
  EXPECT_THAT(NumberParser::Parse("-"), ParseErrorIs(HasSubstr("Unexpected character")));
  EXPECT_THAT(NumberParser::Parse("+-"), ParseErrorIs(HasSubstr("Invalid sign")));
  EXPECT_THAT(NumberParser::Parse("-+"), ParseErrorIs(HasSubstr("Invalid sign")));
}

TEST(NumberParser, Decimal) {
  EXPECT_THAT(NumberParser::Parse("."), ParseErrorIs(HasSubstr("Unexpected character")));

  // Zero decimal digits before the dot are allowed.
  EXPECT_THAT(NumberParser::Parse(".0"), ParseResultIs(Result{0.0, 2}));
  EXPECT_THAT(NumberParser::Parse(".1"), ParseResultIs(Result{0.1, 2}));
  EXPECT_THAT(NumberParser::Parse("-.1"), ParseResultIs(Result{-0.1, 3}));
  EXPECT_THAT(NumberParser::Parse("+.1"), ParseResultIs(Result{0.1, 3}));

  // Numbers ending with a dot are out-of-spec, they should be parsed up until the dot.
  EXPECT_THAT(NumberParser::Parse("0."), ParseResultIs(Result{0.0, 1}));

  // Per the SVG BNF, https://www.w3.org/TR/SVG/paths.html#PathDataBNF, 0.6.5 should parse as 0.6
  // and 0.5:
  EXPECT_THAT(NumberParser::Parse("0.6.5"), ParseResultIs(Result{0.6, 3}));
  EXPECT_THAT(NumberParser::Parse(".5"), ParseResultIs(Result{0.5, 2}));
}

TEST(NumberParser, Exponent) {
  // Zero exponent is valid.
  EXPECT_THAT(NumberParser::Parse("1e0"), ParseResultIs(Result{1.0, 3}));
  EXPECT_THAT(NumberParser::Parse("-1e0"), ParseResultIs(Result{-1.0, 4}));
  EXPECT_THAT(NumberParser::Parse("1e+0"), ParseResultIs(Result{1.0, 4}));
  EXPECT_THAT(NumberParser::Parse("-1e+0"), ParseResultIs(Result{-1.0, 5}));
  EXPECT_THAT(NumberParser::Parse("1e-0"), ParseResultIs(Result{1.0, 4}));
  EXPECT_THAT(NumberParser::Parse("-1e-0"), ParseResultIs(Result{-1.0, 5}));

  // Standard cases.
  EXPECT_THAT(NumberParser::Parse("1e1"), ParseResultIs(Result{10.0, 3}));
  EXPECT_THAT(NumberParser::Parse("-1e1"), ParseResultIs(Result{-10.0, 4}));
  EXPECT_THAT(NumberParser::Parse("1e+1"), ParseResultIs(Result{10.0, 4}));
  EXPECT_THAT(NumberParser::Parse("-1e+1"), ParseResultIs(Result{-10.0, 5}));
  EXPECT_THAT(NumberParser::Parse("1e2"), ParseResultIs(Result{100.0, 3}));
  EXPECT_THAT(NumberParser::Parse("1e-2"), ParseResultIs(Result{0.01, 4}));
  EXPECT_THAT(NumberParser::Parse("+1e2"), ParseResultIs(Result{100.0, 4}));
  EXPECT_THAT(NumberParser::Parse("-1e2"), ParseResultIs(Result{-100.0, 4}));
  EXPECT_THAT(NumberParser::Parse("-1e-2"), ParseResultIs(Result{-0.01, 5}));

  // Uppercase exponent character.
  EXPECT_THAT(NumberParser::Parse("1E2"), ParseResultIs(Result{100.0, 3}));
}

TEST(NumberParser, HugeExponentKeepsItsSign) {
  NumberParser::Options permissive;
  permissive.forbidOutOfRange = false;
  for (const std::string_view magnitude :
       {"9223372036854775807", "9223372036854775808", "9223372036854775809", "18446744073709551615",
        "18446744073709551616", "999999999999999999999999"}) {
    SCOPED_TRACE(magnitude);
    for (const std::string_view sign : {"", "-"}) {
      const std::string positive = std::string(sign) + "0.8777771e" + std::string(magnitude);
      EXPECT_THAT(NumberParser::Parse(positive),
                  ParseErrorIs("Failed to parse number: Out of range"));
      const double infinity = std::numeric_limits<double>::infinity();
      EXPECT_THAT(NumberParser::Parse(positive, permissive),
                  ParseResultIs(Result{sign.empty() ? infinity : -infinity, positive.size()}));
      const std::string negative = std::string(sign) + "0.8777771e-" + std::string(magnitude);
      const auto underflow = NumberParser::Parse(negative);
      ASSERT_THAT(underflow, NoParseError());
      EXPECT_THAT(underflow, ParseResultIs(Result{0.0, negative.size()}));
      EXPECT_EQ(std::signbit(underflow.result().number), !sign.empty());
      EXPECT_THAT(NumberParser::Parse(negative, permissive),
                  ParseResultIs(Result{0.0, negative.size()}));
      const std::string zero = std::string(sign) + "0e" + std::string(magnitude);
      const auto zeroResult = NumberParser::Parse(zero);
      ASSERT_THAT(zeroResult, NoParseError());
      EXPECT_THAT(zeroResult, ParseResultIs(Result{0.0, zero.size()}));
      EXPECT_EQ(std::signbit(zeroResult.result().number), !sign.empty());
    }
  }
}

TEST(NumberParser, LongIntegerExponentCancellationPrecedesClamp) {
  const std::string integer = "1" + std::string(25000, '0');
  const std::string input = integer + "e-25000";
  const auto parsed = NumberParser::Parse(input);
  ASSERT_THAT(parsed, NoParseError());
  EXPECT_EQ(parsed.result().consumedChars, input.size());
  EXPECT_THAT(parsed.result().number, testing::DoubleNear(1.0, 1e-14));
}

TEST(NumberParser, StopsParsingAtCharacter) {
  EXPECT_THAT(NumberParser::Parse("100L200"), ParseResultIs(Result{100.0, 3}));
  EXPECT_THAT(NumberParser::Parse("1e1M1"), ParseResultIs(Result{10.0, 3}));
  EXPECT_THAT(NumberParser::Parse("13,000.56"), ParseResultIs(Result{13.0, 2}));
  EXPECT_THAT(NumberParser::Parse("123.e"), ParseResultIs(Result{123.0, 3}))
      << "Should not consume '.'";

  EXPECT_THAT(NumberParser::Parse("1e"), ParseResultIs(Result{1.0, 1}));
  EXPECT_THAT(NumberParser::Parse("1e-"), ParseResultIs(Result{1.0, 1}));
  EXPECT_THAT(NumberParser::Parse("1e.3"), ParseResultIs(Result{1.0, 1}));
  EXPECT_THAT(NumberParser::Parse("1e2.3"), ParseResultIs(Result{100.0, 3}));

  // Hex should not parse either.
  EXPECT_THAT(NumberParser::Parse("0x1"), ParseResultIs(Result{0.0, 1}));
  EXPECT_THAT(NumberParser::Parse("0X2"), ParseResultIs(Result{0.0, 1}));
}

TEST(NumberParser, InfAndNaN) {
  EXPECT_THAT(NumberParser::Parse("Inf"), ParseErrorIs(HasSubstr("Not finite")));
  EXPECT_THAT(NumberParser::Parse("+Inf"), ParseErrorIs(HasSubstr("Not finite")));
  EXPECT_THAT(NumberParser::Parse("-Inf"), ParseErrorIs(HasSubstr("Not finite")));
  EXPECT_THAT(NumberParser::Parse("NaN"), ParseErrorIs(HasSubstr("Not finite")));
  EXPECT_THAT(NumberParser::Parse("+NaN"), ParseErrorIs(HasSubstr("Not finite")));
  EXPECT_THAT(NumberParser::Parse("-NaN"), ParseErrorIs(HasSubstr("Not finite")));

  EXPECT_THAT(NumberParser::Parse("99e999999999999999"), ParseErrorIs(HasSubstr("Out of range")));
  EXPECT_THAT(NumberParser::Parse("-99e999999999999999"), ParseErrorIs(HasSubstr("Out of range")));
}

TEST(NumberParser, AllowOutOfRange) {
  NumberParser::Options options;
  options.forbidOutOfRange = false;

  // Still don't allow Inf/NaN.
  EXPECT_THAT(NumberParser::Parse("Inf", options), ParseErrorIs(HasSubstr("Not finite")));
  EXPECT_THAT(NumberParser::Parse("+Inf", options), ParseErrorIs(HasSubstr("Not finite")));
  EXPECT_THAT(NumberParser::Parse("-Inf", options), ParseErrorIs(HasSubstr("Not finite")));
  EXPECT_THAT(NumberParser::Parse("NaN", options), ParseErrorIs(HasSubstr("Not finite")));
  EXPECT_THAT(NumberParser::Parse("+NaN", options), ParseErrorIs(HasSubstr("Not finite")));
  EXPECT_THAT(NumberParser::Parse("-NaN", options), ParseErrorIs(HasSubstr("Not finite")));

  // Allow large numbers that become inf.
  EXPECT_THAT(NumberParser::Parse("99e999999999999999", options),
              ParseResultIs(Result{std::numeric_limits<double>::infinity(), 18}));
  EXPECT_THAT(NumberParser::Parse("+99e999999999999999", options),
              ParseResultIs(Result{std::numeric_limits<double>::infinity(), 19}));
  EXPECT_THAT(NumberParser::Parse("-99e999999999999999", options),
              ParseResultIs(Result{-std::numeric_limits<double>::infinity(), 19}));
}

// ---------------------------------------------------------------------------
// Range-accuracy tests: verify that error SourceRanges cover the right span.
// ---------------------------------------------------------------------------

TEST(NumberParser, RangeEmpty) {
  // Empty string => EndOfString for both start and end.
  EXPECT_THAT(NumberParser::Parse(""), ParseErrorEndOfString());
}

TEST(NumberParser, RangeUnexpectedCharacter) {
  // Non-digit at position 0 => range [0,1).
  EXPECT_THAT(NumberParser::Parse("abc"), ParseErrorRange(0, 1));
  // "." alone => no digits, '.' is at offset 0 => [0,1).
  EXPECT_THAT(NumberParser::Parse("."), ParseErrorRange(0, 1));
}

TEST(NumberParser, RangeSignOnly) {
  // "+" or "-" with nothing after => sign is consumed, error points at sign position.
  EXPECT_THAT(NumberParser::Parse("+"), ParseErrorRange(0, 1));
  EXPECT_THAT(NumberParser::Parse("-"), ParseErrorRange(0, 1));
}

TEST(NumberParser, RangeInvalidSign) {
  // "+-" and "-+" => Invalid sign, range covers both sign chars [0,2).
  EXPECT_THAT(NumberParser::Parse("+-0"), ParseErrorRange(0, 2));
  EXPECT_THAT(NumberParser::Parse("-+0"), ParseErrorRange(0, 2));
  EXPECT_THAT(NumberParser::Parse("+-"), ParseErrorRange(0, 2));
  EXPECT_THAT(NumberParser::Parse("-+"), ParseErrorRange(0, 2));
}

TEST(NumberParser, RangeNotFinite) {
  // "Inf" => range covers the three letters [0,3).
  EXPECT_THAT(NumberParser::Parse("Inf"), ParseErrorRange(0, 3));
  // "+Inf" => sign is 1 char, so inf range is [1,4).
  EXPECT_THAT(NumberParser::Parse("+Inf"), ParseErrorRange(1, 4));
  EXPECT_THAT(NumberParser::Parse("-Inf"), ParseErrorRange(1, 4));
  // NaN variants.
  EXPECT_THAT(NumberParser::Parse("NaN"), ParseErrorRange(0, 3));
  EXPECT_THAT(NumberParser::Parse("+NaN"), ParseErrorRange(1, 4));
  EXPECT_THAT(NumberParser::Parse("-NaN"), ParseErrorRange(1, 4));
}

TEST(NumberParser, RangeOutOfRange) {
  // Out-of-range number => range covers entire consumed input [0, totalConsumed).
  EXPECT_THAT(NumberParser::Parse("99e999999999999999"), ParseErrorRange(0, 18));
  EXPECT_THAT(NumberParser::Parse("-99e999999999999999"), ParseErrorRange(0, 19));
}

TEST(NumberParser, BigFraction) {
  EXPECT_THAT(NumberParser::Parse("59.60784313725490196078431372549"),
              ParseResultIs(Result{59.60784313725490196078431372549, 32}));
}

TEST(NumberParser, Exponents) {
  for (int i = std::numeric_limits<double>::min_exponent10;
       i < std::numeric_limits<double>::max_exponent10; i++) {
    std::string number = "1e" + std::to_string(i);
    SCOPED_TRACE(testing::Message() << "Parsing: " << number);

    const auto maybeResult = NumberParser::Parse(number);
    ASSERT_THAT(maybeResult, NoParseError());
    ASSERT_EQ(maybeResult.result().consumedChars, number.size());
    ASSERT_THAT(maybeResult.result().number,
                testing::DoubleEq(std::strtod(number.c_str(), nullptr)));
  }
}

TEST(NumberParser, OverflowedDigits) {
  for (int i = 0; i < std::numeric_limits<double>::max_exponent10; i++) {
    std::string number = "1";
    for (int j = 0; j < i; j++) {
      number += "0";
    }

    const double expected = std::strtod(number.c_str(), nullptr);

    SCOPED_TRACE(testing::Message() << "Parsing: " << number);
    auto maybeResult = NumberParser::Parse(number);
    ASSERT_THAT(maybeResult, NoParseError());

    const Result result = maybeResult.result();
    ASSERT_THAT(result.number, testing::DoubleEq(expected));
    ASSERT_EQ(result.consumedChars, number.size());
  }
}

// An integer one past UINT64_MAX keeps its magnitude: the digit that does not fit raises the
// exponent instead of overflowing the mantissa.
TEST(NumberParser, DigitAddOverflow) {
  const std::string toParse = "18446744073709551619";

  const auto maybeResult = NumberParser::Parse(toParse);
  ASSERT_THAT(maybeResult, NoParseError());
  EXPECT_THAT(maybeResult.result().number,
              testing::DoubleEq(std::strtod(toParse.c_str(), nullptr)));
  EXPECT_EQ(maybeResult.result().consumedChars, toParse.size());
}

// Significands with more digits than a 64-bit mantissa holds keep their magnitude: digits past
// that capacity only shift the decimal exponent (integer part) or are dropped (fraction part).
TEST(NumberParser, LongSignificandsKeepTheirMagnitude) {
  const struct {
    std::string_view input;
    double expected;
  } kCases[] = {
      {"18.500000000000000000", 18.5},
      {"-18.500000000000000000", -18.5},
      {"1.9999999999999999999", 2.0},
      {"184467.488870955161800", 184467.488870955161800},
      {"0.123456789012345678901234567890", 0.123456789012345678901234567890},
      {"123456789012345.678901234567", 123456789012345.678901234567},
      {"9999999999999999999.99", 1e19},
      {"1844674407370955161.5", 1844674407370955161.5},
      {"18446744073709551615.5", 18446744073709551615.5},
      {"99999999999999999999.9", 1e20},
      {"18.500000000000000000e2", 1850.0},
      {"1.9999999999999999999e-3", 0.002},
      // Leading zeros do not use mantissa capacity.
      {"0000000000000000000000018.500000000000000000", 18.5},
      {"-000.00000000000000000000001234567890123456789012", -1.234567890123456789012e-23},
      {"00000000000000000000001.9999999999999999999e-3", 0.002},
  };
  for (const auto& testCase : kCases) {
    SCOPED_TRACE(testing::Message() << "Parsing: " << testCase.input);
    const auto maybeResult = NumberParser::Parse(testCase.input);
    ASSERT_THAT(maybeResult, NoParseError());
    EXPECT_THAT(maybeResult.result().number, WithinOneUlpOf(testCase.expected));
    EXPECT_EQ(maybeResult.result().consumedChars, testCase.input.size());
  }
}

// Digits that do not fit in the mantissa are still consumed, so parsing resumes after the whole
// number rather than inside it.
TEST(NumberParser, DroppedDigitsAreConsumed) {
  const struct {
    std::string_view input;
    double expected;
    size_t consumedChars;
  } kCases[] = {
      {"123456789012345678901234567890px", 123456789012345678901234567890.0, 30},
      {"18.500000000000000000000000000 20", 18.5, 30},
      {"1.99999999999999999999999e2,", 200.0, 27},
  };
  for (const auto& testCase : kCases) {
    SCOPED_TRACE(testing::Message() << "Parsing: " << testCase.input);
    const auto maybeResult = NumberParser::Parse(testCase.input);
    ASSERT_THAT(maybeResult, NoParseError());
    EXPECT_THAT(maybeResult.result().number, WithinOneUlpOf(testCase.expected));
    EXPECT_EQ(maybeResult.result().consumedChars, testCase.consumedChars);
  }
}

/// Returns the distance between two doubles in units in the last place, counting across zero.
int64_t UlpDistance(double lhs, double rhs) {
  const auto ordered = [](double value) {
    int64_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    return bits < 0 ? std::numeric_limits<int64_t>::min() - bits : bits;
  };
  const int64_t distance = ordered(lhs) - ordered(rhs);
  return distance < 0 ? -distance : distance;
}

/// Matches a parse result bit-identical (0 ULPs) to C-locale `strtod`.
MATCHER_P(BitIdenticalToStrtodOf, input,
          "is bit-identical to strtod(\"" + std::string(input) + "\")") {
  const double oracle = std::strtod(std::string(input).c_str(), nullptr);
  const int64_t distance = UlpDistance(arg, oracle);
  *result_listener << "strtod gives " << testing::PrintToString(oracle) << ", " << distance
                   << " ULPs away";
  return distance == 0 && std::signbit(arg) == std::signbit(oracle);
}

/// Parses \p input, which must be fully consumed, and returns the number.
double ParseWhole(std::string_view input) {
  const auto maybeResult = NumberParser::Parse(input);
  EXPECT_THAT(maybeResult, NoParseError());
  EXPECT_EQ(maybeResult.result().consumedChars, input.size());
  return maybeResult.result().number;
}

/// Matches a double that is bit-identical to \p expected.
MATCHER_P(BitIdenticalTo, expected, "is bit-identical to " + testing::PrintToString(expected)) {
  return UlpDistance(arg, expected) == 0 && std::signbit(arg) == std::signbit(expected);
}

// Below 1e-307, 10^exponent is not a normal double; verify exact 0-ULP rounding into subnormals.
TEST(NumberParser, TinyExponentsAreExact) {
  for (const std::string_view input : {
           "2.2250738585072014e-308",  // DBL_MIN
           "2.2250738585072011e-308",  // Rounds up from max subnormal to DBL_MIN
           "4.4501477170144023e-308",
           "1.2345678901234567e-300",
           "1.23456789e-315",
           "6.631236846766476e-316",
           "3.4e-317",
           "7.0e-323",
           "9.8813129168249309e-324",
           "4.9406564584124654e-324",  // Smallest subnormal.
           "2.4703282292062328e-324",  // Just above half the smallest subnormal -> rounds up.
           "-2.4703282292062328e-324",
           "2.4703282292062327e-324",  // Just below half the smallest subnormal -> rounds to 0.
           "-2.4703282292062327e-324",
           "5e-324",
           "123456789012345678e-330",
           "18446744073709551615e-340",
           "-1.2345678901234567e-310",
       }) {
    SCOPED_TRACE(testing::Message() << "Parsing: " << input);
    EXPECT_THAT(ParseWhole(input), BitIdenticalToStrtodOf(input));
  }
}

// A deterministic sample of long significands whose exponents put 10^exponent below the normal
// range: every result must be bit-identical (0 ULPs) to strtod.
TEST(NumberParser, TinyExponentSweepMatchesStrtod) {
  std::mt19937_64 random(20261114);
  for (int i = 0; i < 2000; ++i) {
    std::string input = std::to_string(1 + random() % 9);
    const int digits = 17 + static_cast<int>(random() % 3);
    for (int digit = 1; digit < digits; ++digit) {
      input += static_cast<char>('0' + random() % 10);
    }
    input += "e" + std::to_string(-326 + static_cast<int>(random() % 18));

    SCOPED_TRACE(testing::Message() << "Parsing: " << input);
    ASSERT_THAT(ParseWhole(input), BitIdenticalToStrtodOf(input));
  }
}

// Verify exact 0-ULP rounding across known hard cases, power-of-10 edge cases, and DBL_MAX.
TEST(NumberParser, ExactRoundingAndDblMaxBoundaries) {
  for (const std::string_view input : {
           "1e-23",
           "1e23",
           "1e210",
           "0.00000000000000000000001",
           "1e-305",
           "1e-307",
           "7.761314664591695623e-11",
           "2.6900626571617834e-8",
           "3.575336580101138165e-6",
           "9812417723648715677e-302",
           "831462859679879873e178",
           "609278379941368656e14",
           "1.7e-100",
           // Values that round down to DBL_MAX must succeed rather than reporting out of range.
           "1.7976931348623157e308",
           "1.7976931348623158e308",
           "-1.7976931348623158e308",
           "179769313486231570000e288",
           "1.797693134862315807937289714053e308",
       }) {
    SCOPED_TRACE(testing::Message() << "Parsing: " << input);
    EXPECT_THAT(ParseWhole(input), BitIdenticalToStrtodOf(input));
  }

  // Exact midpoint 1 + 2^-53 = 1.00000000000000011102230246251565404236316680908203125 rounds
  // to even (1.0), whereas a sticky non-zero digit past 768 significant digits breaks the tie up.
  const std::string exactTie = "1.00000000000000011102230246251565404236316680908203125";
  EXPECT_THAT(ParseWhole(exactTie), BitIdenticalTo(1.0));
  const std::string aboveTiePast768 = exactTie + std::string(750, '0') + "1";
  EXPECT_THAT(ParseWhole(aboveTiePast768), BitIdenticalTo(std::nextafter(1.0, 2.0)));
  EXPECT_THAT(ParseWhole(aboveTiePast768), BitIdenticalToStrtodOf(aboveTiePast768));

  // Exact DBL_MAX overflow midpoint ((2^53 - 0.5) * 2^971
  // = 1.797693134862315807937289714053034...e308) and above must report Out of range.
  NumberParser::Options permissive;
  permissive.forbidOutOfRange = false;
  for (const std::string_view input : {
           "1.7976931348623159e308",
           "1.7976931348623158079372897140531e308",
           "-1.7976931348623159e308",
       }) {
    SCOPED_TRACE(testing::Message() << "Parsing overflow: " << input);
    EXPECT_THAT(NumberParser::Parse(input), ParseErrorIs("Failed to parse number: Out of range"));
    const double expectedInf = input.front() == '-' ? -std::numeric_limits<double>::infinity()
                                                    : std::numeric_limits<double>::infinity();
    EXPECT_THAT(NumberParser::Parse(input, permissive),
                ParseResultIs(Result{expectedInf, input.size()}));
  }
}

// Verify exact 0-ULP agreement with C-locale strtod across all exponent bands.
TEST(NumberParser, AllExponentBandsMatchStrtodBitIdentically) {
  std::mt19937_64 random(20261206);
  struct Band {
    int minExp;
    int maxExp;
    int count;
  };
  const Band kBands[] = {
      {-324, -308, 1500}, {-307, -23, 2500}, {-22, 22, 2500}, {23, 307, 2500}, {308, 308, 500},
  };
  for (const Band& band : kBands) {
    for (int i = 0; i < band.count; ++i) {
      const bool neg = (random() & 1ULL) != 0;
      const int digits = 1 + static_cast<int>(random() % 22);
      const int expRange = band.maxExp - band.minExp + 1;
      const int scientificExp = band.minExp + static_cast<int>(random() % expRange);
      std::string input = neg ? "-" : "";
      // Keep scientificExp == 308 below the DBL_MAX overflow midpoint so strtod stays finite.
      const int firstDigit = scientificExp == 308 ? 1 : 1 + static_cast<int>(random() % 9);
      input += static_cast<char>('0' + firstDigit);
      if (digits > 1) {
        input += '.';
        for (int d = 1; d < digits; ++d) {
          const int nextDigit = (scientificExp == 308 && d == 1) ? static_cast<int>(random() % 7)
                                                                 : static_cast<int>(random() % 10);
          input += static_cast<char>('0' + nextDigit);
        }
      }
      input += "e" + std::to_string(scientificExp);

      SCOPED_TRACE(testing::Message() << "Parsing: " << input);
      ASSERT_THAT(ParseWhole(input), BitIdenticalToStrtodOf(input));
    }
  }
}

}  // namespace donner::parser
