#include "donner/css/parser/ColorParser.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <limits>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "donner/base/tests/ParseResultTestUtils.h"
#include "donner/base/tests/ScopedCtypeLocale.h"
#include "donner/css/Color.h"

using testing::ElementsAre;
using testing::Eq;
using testing::Optional;

namespace donner::css::parser {

TEST(Color, ColorPrintTo) {
  EXPECT_EQ(testing::PrintToString(Color(RGBA(0x11, 0x22, 0x33, 0x44))), "rgba(17, 34, 51, 68)");
  EXPECT_EQ(testing::PrintToString(Color(Color::CurrentColor())), "currentColor");

  EXPECT_EQ(testing::PrintToString(RgbHex(0xFFFFFF)), "rgba(255, 255, 255, 255)");
  EXPECT_EQ(testing::PrintToString(RgbHex(0x000000)), "rgba(0, 0, 0, 255)");
  EXPECT_EQ(testing::PrintToString(RgbHex(0x123456)), "rgba(18, 52, 86, 255)");

  EXPECT_EQ(testing::PrintToString(RgbaHex(0xFFFFFF00)), "rgba(255, 255, 255, 0)");
  EXPECT_EQ(testing::PrintToString(RgbaHex(0x000000CC)), "rgba(0, 0, 0, 204)");
  EXPECT_EQ(testing::PrintToString(RgbaHex(0x12345678)), "rgba(18, 52, 86, 120)");
}

TEST(ColorParser, Empty) {
  EXPECT_THAT(ColorParser::Parse({}), ParseErrorIs("No color found"));
  EXPECT_THAT(ColorParser::ParseString(""), ParseErrorIs("No color found"));
}

TEST(ColorParser, ByName) {
  EXPECT_THAT(ColorParser::Parse(std::initializer_list<ComponentValue>{
                  ComponentValue(Token(Token::Ident("blue"), 0))  //
              }),
              ParseResultIs(Color(RGBA(0, 0, 255, 255))));
  EXPECT_THAT(ColorParser::ParseString("blue"), ParseResultIs(Color(RGBA(0, 0, 255, 255))));

  // Named colors are ASCII case-insensitive.
  EXPECT_THAT(ColorParser::ParseString("bLuE"), ParseResultIs(Color(RGBA(0, 0, 255, 255))));
  EXPECT_THAT(ColorParser::ParseString("Transparent"), ParseResultIs(Color(RGBA(0, 0, 0, 0))));
  EXPECT_THAT(ColorParser::ParseString("CornflowerBlue"),
              ParseResultIs(Color(RGBA(100, 149, 237, 255))));
  EXPECT_THAT(ColorParser::ParseString("rebeccapurple"),
              ParseResultIs(Color(RGBA(102, 51, 153, 255))));
  EXPECT_THAT(ColorParser::ParseString("RebeccaPurple"),
              ParseResultIs(Color(RGBA(102, 51, 153, 255))));

  // Invalid colors generate a parse error.
  EXPECT_THAT(ColorParser::Parse(std::initializer_list<ComponentValue>{
                  ComponentValue(Token(Token::Ident("test"), 0))  //
              }),
              ParseErrorIs("Invalid color 'test'"));
  EXPECT_THAT(ColorParser::ParseString("test"), ParseErrorIs("Invalid color 'test'"));
}

TEST(ColorParser, Hash) {
  EXPECT_THAT(ColorParser::Parse(std::initializer_list<ComponentValue>{
                  ComponentValue(Token(Token::Hash(Token::Hash::Type::Id, "0000FF"), 0))  //
              }),
              ParseResultIs(Color(RGBA(0, 0, 255, 255))));
  EXPECT_THAT(ColorParser::ParseString("#FF0000"), ParseResultIs(Color(RGBA(255, 0, 0, 255))));

  EXPECT_THAT(ColorParser::ParseString("#FFF"), ParseResultIs(Color(RGBA(255, 255, 255, 255))));
  EXPECT_THAT(ColorParser::ParseString("#ABCD"),
              ParseResultIs(Color(RGBA(0xAA, 0xBB, 0xCC, 0xDD))));
  EXPECT_THAT(ColorParser::ParseString("#ABCdef"),
              ParseResultIs(Color(RGBA(0xAB, 0xCD, 0xEF, 0xFF))));
  EXPECT_THAT(ColorParser::ParseString("#abcDEF"),
              ParseResultIs(Color(RGBA(0xAB, 0xCD, 0xEF, 0xFF))));

  EXPECT_THAT(ColorParser::ParseString("#112233"),
              ParseResultIs(Color(RGBA(0x11, 0x22, 0x33, 0xFF))));
  EXPECT_THAT(ColorParser::ParseString("#11223344"),
              ParseResultIs(Color(RGBA(0x11, 0x22, 0x33, 0x44))));
}

TEST(ColorParser, Whitespace) {
  EXPECT_THAT(ColorParser::Parse(std::initializer_list<ComponentValue>{
                  ComponentValue(Token(Token::Whitespace(" \t"), 0)),
                  ComponentValue(Token(Token::Hash(Token::Hash::Type::Id, "0000FF"), 0))  //
              }),
              ParseResultIs(Color(RGBA(0, 0, 255, 255))));
  EXPECT_THAT(ColorParser::ParseString(" \t  #FF0000  "),
              ParseResultIs(Color(RGBA(255, 0, 0, 255))));
  EXPECT_THAT(ColorParser::ParseString("\nblue"), ParseResultIs(Color(RGBA(0, 0, 255, 255))));
}

TEST(ColorParser, ExtraTokens) {
  EXPECT_THAT(ColorParser::ParseString(" \t  #FF0000  abc "),
              ParseErrorIs("Expected a single color"));
}

TEST(ColorParser, InvalidHash) {
  EXPECT_THAT(ColorParser::ParseString("#"), ParseErrorIs("Unexpected token when parsing color"));
  EXPECT_THAT(ColorParser::ParseString("#G"), ParseErrorIs("'#G' is not a hex number"));
  EXPECT_THAT(ColorParser::ParseString("#GHI"), ParseErrorIs("'#GHI' is not a hex number"));

  EXPECT_THAT(ColorParser::ParseString("#A"), ParseErrorIs("'#A' is not a color"));
  EXPECT_THAT(ColorParser::ParseString("#AB"), ParseErrorIs("'#AB' is not a color"));
  // 3 and 4 are valid.
  EXPECT_THAT(ColorParser::ParseString("#ABCDE"), ParseErrorIs("'#ABCDE' is not a color"));
  // 6 is valid.
  EXPECT_THAT(ColorParser::ParseString("#1234567"), ParseErrorIs("'#1234567' is not a color"));
  // 8 is valid.
  EXPECT_THAT(ColorParser::ParseString("#123456789"), ParseErrorIs("'#123456789' is not a color"));
}

TEST(ColorParser, Block) {
  EXPECT_THAT(ColorParser::ParseString("{ block }"),
              ParseErrorIs("Unexpected block when parsing color"));
}

TEST(ColorParser, FunctionNotImplemented) {
  EXPECT_THAT(ColorParser::ParseString("device-cmyk(1,2,3)"), ParseErrorIs("Not implemented"));
}

TEST(ColorParser, FunctionError) {
  EXPECT_THAT(ColorParser::ParseString("not-supported(1,2,3)"),
              ParseErrorIs("Unsupported color function 'not-supported'"));
  EXPECT_THAT(ColorParser::ParseString("_(1,2,3)"), ParseErrorIs("Unsupported color function '_'"));

  EXPECT_THAT(ColorParser::ParseString("rgb({})"),
              ParseErrorIs("Unexpected token when parsing function 'rgb'"));
}

TEST(ColorParser, TrySkipSlash) {
  // Found slash.
  EXPECT_THAT(ColorParser::ParseString("rgb(20% 10% 5% / 50%)"),
              ParseResultIs(Color(RGBA(51, 26, 13, 128))));
  // Invalid tokens.
  EXPECT_THAT(ColorParser::ParseString("rgb(20% 10% 5% , 50%)"),
              ParseErrorIs("Missing delimiter for alpha when parsing function 'rgb'"));
  EXPECT_THAT(ColorParser::ParseString("rgb(20% 10% 5% {})"),
              ParseErrorIs("Missing delimiter for alpha when parsing function 'rgb'"));
  EXPECT_THAT(ColorParser::ParseString("rgb(20% 10% 5% ;)"),
              ParseErrorIs("Missing delimiter for alpha when parsing function 'rgb'"));
}

TEST(ColorParser, Rgb) {
  // Validate pure RGB.
  EXPECT_THAT(ColorParser::ParseString("rgb(1,2, 3)"), ParseResultIs(Color(RGBA(1, 2, 3, 255))));
  EXPECT_THAT(ColorParser::ParseString("rgb(3 4 5)"), ParseResultIs(Color(RGBA(3, 4, 5, 255))));

  // rgba is an alias for rgb.
  EXPECT_THAT(ColorParser::ParseString("rgba(1,2, 3)"), ParseResultIs(Color(RGBA(1, 2, 3, 255))));
  EXPECT_THAT(ColorParser::ParseString("rgba(3 4 5)"), ParseResultIs(Color(RGBA(3, 4, 5, 255))));

  // Errors if commas are inconsistent.
  EXPECT_THAT(ColorParser::ParseString("rgb(3 4, 5)"),
              ParseErrorIs("Unexpected token when parsing function 'rgb'"));
  EXPECT_THAT(ColorParser::ParseString("rgb(3, 4 5)"),
              ParseErrorIs("Missing comma when parsing function 'rgb'"));

  // With alpha.
  EXPECT_THAT(ColorParser::ParseString("rgb(1, 2, 3, 0.02)"),
              ParseResultIs(Color(RGBA(1, 2, 3, 5))));
  EXPECT_THAT(ColorParser::ParseString("rgb(5 6 7 / 8%)"), ParseResultIs(Color(RGBA(5, 6, 7, 20))));

  // Invalid alpha.
  EXPECT_THAT(ColorParser::ParseString("rgb(5 6 7 / 5in)"), ParseErrorIs("Unexpected alpha value"));

  // Alpha is clamped.
  EXPECT_THAT(ColorParser::ParseString("rgb(1, 2, 3, 2)"),
              ParseResultIs(Color(RGBA(1, 2, 3, 255))));
  EXPECT_THAT(ColorParser::ParseString("rgb(1, 2, 3, -1)"), ParseResultIs(Color(RGBA(1, 2, 3, 0))));

  // Percentages.
  EXPECT_THAT(ColorParser::ParseString("rgb(50%, 30%, 10%)"),
              ParseResultIs(Color(RGBA(128, 77, 26, 255))));
  EXPECT_THAT(ColorParser::ParseString("rgb( 5% 10% 20% )"),
              ParseResultIs(Color(RGBA(13, 26, 51, 255))));

  EXPECT_THAT(ColorParser::ParseString("rgb( 1%, 10%, 30%, 80% )"),
              ParseResultIs(Color(RGBA(3, 26, 77, 204))));
  EXPECT_THAT(ColorParser::ParseString("rgb(20% 10% 5% / 50%)"),
              ParseResultIs(Color(RGBA(51, 26, 13, 128))));

  // Without spacing
  EXPECT_THAT(ColorParser::ParseString("rgb(1%,10%,30%,80%)"),
              ParseResultIs(Color(RGBA(3, 26, 77, 204))));
  EXPECT_THAT(ColorParser::ParseString("rgb(20%10%5%/50%)"),
              ParseResultIs(Color(RGBA(51, 26, 13, 128))));
}

// 10%, 30%, 50%, 70% and 90% of 255 are half way between two integers.
TEST(ColorParser, HalfwayChannelsRoundTowardsPositiveInfinity) {
  EXPECT_THAT(ColorParser::ParseString("rgb(20% 50% 50%)"),
              ParseResultIs(Color(RGBA(0x33, 0x80, 0x80, 255))));
  EXPECT_THAT(ColorParser::ParseString("rgb(10%, 30%, 50%)"),
              ParseResultIs(Color(RGBA(26, 77, 128, 255))));
  EXPECT_THAT(ColorParser::ParseString("rgb(70% 90% 100%)"),
              ParseResultIs(Color(RGBA(179, 230, 255, 255))));
  EXPECT_THAT(ColorParser::ParseString("rgb(0.5 1.5 2.5)"),
              ParseResultIs(Color(RGBA(1, 2, 3, 255))));
  EXPECT_THAT(ColorParser::ParseString("rgb(0.49 1.49 2.49)"),
              ParseResultIs(Color(RGBA(0, 1, 2, 255))));

  for (const auto& [alpha, expected] : std::vector<std::pair<std::string, uint8_t>>{{"10%", 26},
                                                                                    {"30%", 77},
                                                                                    {"50%", 128},
                                                                                    {"70%", 179},
                                                                                    {"90%", 230},
                                                                                    {"0.1", 26},
                                                                                    {"0.3", 77},
                                                                                    {"0.5", 128},
                                                                                    {"0.7", 179},
                                                                                    {"0.9", 230}}) {
    SCOPED_TRACE(alpha);
    EXPECT_THAT(ColorParser::ParseString("rgb(1 2 3 / " + alpha + ")"),
                ParseResultIs(Color(RGBA(1, 2, 3, expected))));
    EXPECT_THAT(ColorParser::ParseString("hsl(0 0% 0% / " + alpha + ")"),
                ParseResultIs(Color(RGBA(0, 0, 0, expected))));
    EXPECT_THAT(ColorParser::ParseString("lab(0 0 0 / " + alpha + ")"),
                ParseResultIs(Color(RGBA(0, 0, 0, expected))));
  }

  // The HWB conversion leaves these channels one unit in the last place below the half.
  EXPECT_THAT(ColorParser::ParseString("hwb(0 0% 90%)"), ParseResultIs(Color(RGBA(26, 0, 0, 255))));
  EXPECT_THAT(ColorParser::ParseString("hwb(0 5% 50%)"),
              ParseResultIs(Color(RGBA(128, 13, 13, 255))));
  EXPECT_THAT(ColorParser::ParseString("hwb(0 30% 10%)"),
              ParseResultIs(Color(RGBA(230, 77, 77, 255))));
}

TEST(ColorParser, HslHalfwayChannelsRoundTowardsPositiveInfinity) {
  for (const auto& [input, expected] : std::vector<std::pair<std::string_view, RGBA>>{
           {"hsl(194 100% 50%)", RGBA(0, 196, 255, 255)},
           {"hsl(190 100% 50%)", RGBA(0, 213, 255, 255)},
           {"hsl(2 100% 50%)", RGBA(255, 9, 0, 255)},
           {"hsl(0 80% 50%)", RGBA(230, 26, 26, 255)},
           {"hsl(0 0% 30%)", RGBA(77, 77, 77, 255)},
           {"hsl(0, 0%, 90%)", RGBA(230, 230, 230, 255)},
       }) {
    SCOPED_TRACE(input);
    const auto parsed = ColorParser::ParseString(input);
    ASSERT_THAT(parsed, NoParseError());
    EXPECT_THAT(parsed.result().asRGBA(), Eq(expected));
  }
}

TEST(ColorParser, HslAndHwbAgreeOnEqualColors) {
  for (int hue = 0; hue < 360; ++hue) {
    // At full saturation the whiteness is 2L - 100% above half lightness, and the blackness is
    // 100% - 2L below it.
    for (int lightness = 5; lightness <= 95; lightness += 5) {
      const int whiteness = std::max(0, 2 * lightness - 100);
      const int blackness = std::max(0, 100 - 2 * lightness);
      const std::string hsl =
          "hsl(" + std::to_string(hue) + " 100% " + std::to_string(lightness) + "%)";
      const std::string hwb = "hwb(" + std::to_string(hue) + " " + std::to_string(whiteness) +
                              "% " + std::to_string(blackness) + "%)";
      SCOPED_TRACE(hsl + " and " + hwb);
      const auto parsedHsl = ColorParser::ParseString(hsl);
      const auto parsedHwb = ColorParser::ParseString(hwb);
      ASSERT_THAT(parsedHsl, NoParseError());
      ASSERT_THAT(parsedHwb, NoParseError());
      EXPECT_THAT(parsedHsl.result().asRGBA(), Eq(parsedHwb.result().asRGBA()));
    }
  }
}

TEST(ColorParser, MathHueMatchesPlainHue) {
  for (int hue = 0; hue < 360; ++hue) {
    const std::string number = std::to_string(hue);
    SCOPED_TRACE(number);
    const auto plain = ColorParser::ParseString("hsl(" + number + "deg 100% 50%)");
    const auto math = ColorParser::ParseString("hsl(calc(" + number + "deg * 1) 100% 50%)");
    ASSERT_THAT(plain, NoParseError());
    ASSERT_THAT(math, NoParseError());
    EXPECT_THAT(math.result().asRGBA(), Eq(plain.result().asRGBA()));
  }
}

TEST(ColorParser, RgbErrors) {
  EXPECT_THAT(ColorParser::ParseString("rgb(1)"),
              ParseErrorIs("Unexpected EOF when parsing function 'rgb'"));
  EXPECT_THAT(ColorParser::ParseString("rgb(1%)"),
              ParseErrorIs("Unexpected EOF when parsing function 'rgb'"));
  EXPECT_THAT(ColorParser::ParseString("rgb(invalid)"),
              ParseErrorIs("Unexpected token when parsing function 'rgb'"));
  EXPECT_THAT(ColorParser::ParseString("rgb(1 2%)"),
              ParseErrorIs("Unexpected EOF when parsing function 'rgb'"));
  EXPECT_THAT(ColorParser::ParseString("rgb(1, 2, 3%)"),
              ParseErrorIs("Unexpected token when parsing function 'rgb'"));
  EXPECT_THAT(ColorParser::ParseString("rgb(1%, 2, 3%)"),
              ParseErrorIs("Unexpected token when parsing function 'rgb'"));
  EXPECT_THAT(ColorParser::ParseString("rgb(1 2 3/)"),
              ParseErrorIs("Unexpected EOF when parsing function 'rgb'"));
  EXPECT_THAT(ColorParser::ParseString("rgb(1 2 / 3)"),
              ParseErrorIs("Unexpected token when parsing function 'rgb'"));
  EXPECT_THAT(ColorParser::ParseString("rgb(1 2 3 / 4/)"),
              ParseErrorIs("Additional tokens when parsing function 'rgb'"));
  EXPECT_THAT(ColorParser::ParseString("rgb(1,2,3,4,5)"),
              ParseErrorIs("Additional tokens when parsing function 'rgb'"));
  EXPECT_THAT(ColorParser::ParseString("rgb(1 invalid)"),
              ParseErrorIs("Unexpected token when parsing function 'rgb'"));
}

TEST(ColorParser, Hsl) {
  EXPECT_THAT(ColorParser::ParseString("hsl(0 50% 10%)"),
              ParseResultIs(Color(RGBA(38, 13, 13, 255))));
  EXPECT_THAT(ColorParser::ParseString("hsl(  180deg, 50%, 50%  )"),
              ParseResultIs(Color(RGBA(64, 191, 191, 255))));
  EXPECT_THAT(ColorParser::ParseString("hsl(3.14159265359rad 50% 50%)"),
              ParseResultIs(Color(RGBA(64, 191, 191, 255))));

  // hsla is an alias for hsl.
  EXPECT_THAT(ColorParser::ParseString("hsla(180deg 50% 50%)"),
              ParseResultIs(Color(RGBA(64, 191, 191, 255))));

  // Errors if commas are inconsistent.
  EXPECT_THAT(ColorParser::ParseString("hsl(3deg 4%, 5%)"),
              ParseErrorIs("Unexpected token when parsing function 'hsl'"));
  EXPECT_THAT(ColorParser::ParseString("hsla(0, 4% 5%)"),
              ParseErrorIs("Missing comma when parsing function 'hsla'"));

  // With alpha.
  EXPECT_THAT(ColorParser::ParseString("hsl(1, 2%, 3%, 0.04)"),
              ParseResultIs(Color(RGBA(8, 8, 7, 10))));
  EXPECT_THAT(ColorParser::ParseString("hsla(5grad 6% 7% / 8%)"),
              ParseResultIs(Color(RGBA(19, 17, 17, 20))));

  // Invalid alpha.
  EXPECT_THAT(ColorParser::ParseString("hsla(5grad 6% 7% / 30mm)"),
              ParseErrorIs("Unexpected alpha value"));

  // Without spacing.
  EXPECT_THAT(ColorParser::ParseString("hsl(1deg,2%,3%,0.04)"),
              ParseResultIs(Color(RGBA(8, 8, 7, 10))));
  // Space after 'deg' is required to separate the token.
  EXPECT_THAT(ColorParser::ParseString("hsla(5deg 6%7%/8%)"),
              ParseResultIs(Color(RGBA(19, 17, 17, 20))));
}

TEST(ColorParser, HslHues) {
  // All units.
  EXPECT_THAT(ColorParser::ParseString("hsl(0 50% 10%)"),
              ParseResultIs(Color(RGBA(38, 13, 13, 255))));
  EXPECT_THAT(ColorParser::ParseString("hsl(270deg 60% 50%)"),
              ParseResultIs(Color(RGBA(128, 51, 204, 255))));
  EXPECT_THAT(ColorParser::ParseString("hsla(800grad 40% 30%)"),
              ParseResultIs(Color(RGBA(107, 46, 46, 255))));
  EXPECT_THAT(ColorParser::ParseString("hsla(0.9turn 30% 80%)"),
              ParseResultIs(Color(RGBA(219, 189, 207, 255))));

  // Invalid hues.
  EXPECT_THAT(ColorParser::ParseString("hsl(invalid)"),
              ParseErrorIs("Unexpected token when parsing angle"));
  EXPECT_THAT(ColorParser::ParseString("hsl(5in)"),
              ParseErrorIs("Angle has unexpected dimension 'in'"));
  EXPECT_THAT(ColorParser::ParseString("hsl({})"),
              ParseErrorIs("Unexpected token when parsing function 'hsl'"));
}

TEST(ColorParser, HslErrors) {
  EXPECT_THAT(ColorParser::ParseString("hsl(1)"),
              ParseErrorIs("Unexpected EOF when parsing function 'hsl'"));
  EXPECT_THAT(ColorParser::ParseString("hsla(1turn)"),
              ParseErrorIs("Unexpected EOF when parsing function 'hsla'"));
  EXPECT_THAT(ColorParser::ParseString("hsl(1 2)"),
              ParseErrorIs("Unexpected EOF when parsing function 'hsl'"));
  EXPECT_THAT(ColorParser::ParseString("hsla(1, 2%, 3)"),
              ParseErrorIs("Unexpected token when parsing function 'hsla'"));
  EXPECT_THAT(ColorParser::ParseString("hsl(1, 2, 3%)"),
              ParseErrorIs("Unexpected token when parsing function 'hsl'"));
  EXPECT_THAT(ColorParser::ParseString("hsl(1 2% 3%/)"),
              ParseErrorIs("Unexpected EOF when parsing function 'hsl'"));
  EXPECT_THAT(ColorParser::ParseString("hsl(1 2 / 3)"),
              ParseErrorIs("Unexpected token when parsing function 'hsl'"));
  EXPECT_THAT(ColorParser::ParseString("hsla(1 2% 3% / 4/)"),
              ParseErrorIs("Additional tokens when parsing function 'hsla'"));
  EXPECT_THAT(ColorParser::ParseString("hsl(1,2%,3%,4,5)"),
              ParseErrorIs("Additional tokens when parsing function 'hsl'"));
  EXPECT_THAT(ColorParser::ParseString("hsl(1 invalid)"),
              ParseErrorIs("Unexpected token when parsing function 'hsl'"));
}

TEST(ColorParser, Hwb) {
  // Basic HWB color parsing
  EXPECT_THAT(ColorParser::ParseString("hwb(0 0% 0%)"), ParseResultIs(Color(RGBA(255, 0, 0, 255))));
  EXPECT_THAT(ColorParser::ParseString("hwb(120 0% 0%)"),
              ParseResultIs(Color(RGBA(0, 255, 0, 255))));
  EXPECT_THAT(ColorParser::ParseString("hwb(240 0% 0%)"),
              ParseResultIs(Color(RGBA(0, 0, 255, 255))));

  // HWB with alpha
  EXPECT_THAT(ColorParser::ParseString("hwb(0 0% 0% / 0.5)"),
              ParseResultIs(Color(RGBA(255, 0, 0, 128))));
  EXPECT_THAT(ColorParser::ParseString("hwb(120 0% 0% / 25%)"),
              ParseResultIs(Color(RGBA(0, 255, 0, 64))));

  // HWB with percentages (CSS Color 4 hwbToRgb conversion)
  EXPECT_THAT(ColorParser::ParseString("hwb(0 50% 50%)"),
              ParseResultIs(Color(RGBA(128, 128, 128, 255))));
  EXPECT_THAT(ColorParser::ParseString("hwb(240 30% 30% / 80%)"),
              ParseResultIs(Color(RGBA(77, 77, 179, 204))));
  EXPECT_THAT(ColorParser::ParseString("hwb(0 80% 40%)"),
              ParseResultIs(Color(RGBA(170, 170, 170, 255))));
  EXPECT_THAT(ColorParser::ParseString("hwb(0 100% 0%)"),
              ParseResultIs(Color(RGBA(255, 255, 255, 255))));
  EXPECT_THAT(ColorParser::ParseString("hwb(0 0% 100%)"), ParseResultIs(Color(RGBA(0, 0, 0, 255))));
  EXPECT_THAT(ColorParser::ParseString("hwb(30 20% 40%)"),
              ParseResultIs(Color(RGBA(153, 102, 51, 255))));
  EXPECT_THAT(ColorParser::ParseString("hwb(194 0% 0%)"),
              ParseResultIs(Color(RGBA(0, 196, 255, 255))));
  EXPECT_THAT(ColorParser::ParseString("hwb(-120 20% 20%)"),
              ParseResultIs(Color(RGBA(51, 51, 204, 255))));
  EXPECT_THAT(ColorParser::ParseString("hwb(480 20% 20%)"),
              ParseResultIs(Color(RGBA(51, 204, 51, 255))));

  // Errors
  EXPECT_THAT(ColorParser::ParseString("hwb(0 0% 0% / invalid)"),
              ParseErrorIs("Unexpected alpha value"));
  EXPECT_THAT(ColorParser::ParseString("hwb(0 0% 0% /)"),
              ParseErrorIs("Unexpected EOF when parsing function 'hwb'"));
  EXPECT_THAT(ColorParser::ParseString("hwb(0 0% 0% 0% 0%)"),
              ParseErrorIs("Missing delimiter for alpha when parsing function 'hwb'"));
}

TEST(ColorParser, HwbErrors) {
  // Invalid hues
  EXPECT_THAT(ColorParser::ParseString("hwb(120invalidunit)"),
              ParseErrorIs("Angle has unexpected dimension 'invalidunit'"));
  EXPECT_THAT(ColorParser::ParseString("hwb(120%)"),
              ParseErrorIs("Unexpected token when parsing angle"));

  // Invalid whiteness
  EXPECT_THAT(ColorParser::ParseString("hwb(120 0deg)"),
              ParseErrorIs("Unexpected token when parsing function 'hwb'"));

  // Invalid blackness
  EXPECT_THAT(ColorParser::ParseString("hwb(120 0% 0deg)"),
              ParseErrorIs("Unexpected token when parsing function 'hwb'"));

  // There is no legacy syntax with commas.
  for (const std::string_view input :
       {"hwb(120, 0% 0% 0%)", "hwb(120, 0%, 0%)", "hwb(120, 0%, 0%, 0.5)", "hwb(120 0%, 0%)"}) {
    SCOPED_TRACE(input);
    EXPECT_THAT(ColorParser::ParseString(input),
                ParseErrorIs("Unexpected token when parsing function 'hwb'"));
  }
}

TEST(ColorParser, Lab) {
  // Valid lab() parsing
  // Mid gray (L=50%, a=0, b=0)
  EXPECT_THAT(ColorParser::ParseString("lab(50% 0 0)"),
              ParseResultIs(Color(RGBA(119, 119, 119, 255))));
  EXPECT_THAT(ColorParser::ParseString("lab(50 0 0)"),
              ParseResultIs(Color(RGBA(119, 119, 119, 255))));
  // White (L=100%)
  EXPECT_THAT(ColorParser::ParseString("lab(100% 0 0)"),
              ParseResultIs(Color(RGBA(255, 255, 255, 255))));
  // Black (L=0%)
  EXPECT_THAT(ColorParser::ParseString("lab(0% 0 0)"), ParseResultIs(Color(RGBA(0, 0, 0, 255))));
  // Red color
  EXPECT_THAT(ColorParser::ParseString("lab(54.29% 80.81 69.89)"),
              ParseResultIs(Color(RGBA(255, 0, 0, 255))));
  // With alpha value
  EXPECT_THAT(ColorParser::ParseString("lab(50% 0 0 / 0.5)"),
              ParseResultIs(Color(RGBA(119, 119, 119, 128))));
  EXPECT_THAT(ColorParser::ParseString("lab(50% 0 0 / 50%)"),
              ParseResultIs(Color(RGBA(119, 119, 119, 128))));
  // Percentages for a and b
  EXPECT_THAT(ColorParser::ParseString("lab(50% 20% -40%)"),
              ParseResultIs(Color(RGBA(123, 106, 205, 255))));
  // Percentages beyond 100% are not clamped: 125% of 125 is 156.25.
  EXPECT_THAT(ColorParser::ParseString("lab(50% 125% 0)"),
              ParseResultIs(Color(RGBA(249, 0, 132, 255))));
  EXPECT_THAT(ColorParser::ParseString("lab(50 156.25 0)"),
              ParseResultIs(Color(RGBA(249, 0, 132, 255))));
  // Clamping L below 0%
  EXPECT_THAT(ColorParser::ParseString("lab(-10% 0 0)"), ParseResultIs(Color(RGBA(0, 0, 0, 255))));
  // Clamping L below 0%
  EXPECT_THAT(ColorParser::ParseString("lab(-10 0 0)"), ParseResultIs(Color(RGBA(0, 0, 0, 255))));
  // Clamping L above 100%
  EXPECT_THAT(ColorParser::ParseString("lab(110% 0 0)"),
              ParseResultIs(Color(RGBA(255, 255, 255, 255))));
  EXPECT_THAT(ColorParser::ParseString("lab(110 0 0)"),
              ParseResultIs(Color(RGBA(255, 255, 255, 255))));
}

TEST(ColorParser, LabErrors) {
  // Unexpected eof when parsing L.
  EXPECT_THAT(ColorParser::ParseString("lab()"),
              ParseErrorIs("Unexpected EOF when parsing function 'lab'"));

  // Invalid L token: not a Number or Percentage.
  EXPECT_THAT(ColorParser::ParseString("lab(foo 10 20)"),
              ParseErrorIs("Unexpected token when parsing function 'lab'"));

  // Invalid A token.
  EXPECT_THAT(ColorParser::ParseString("lab(50% foo 20)"),
              ParseErrorIs("Unexpected token when parsing function 'lab'"));
  // Unexpected eof when parsing A.
  EXPECT_THAT(ColorParser::ParseString("lab(50%)"),
              ParseErrorIs("Unexpected EOF when parsing function 'lab'"));

  // Invalid B token.
  EXPECT_THAT(ColorParser::ParseString("lab(50% 10 foo)"),
              ParseErrorIs("Unexpected token when parsing function 'lab'"));
  // Unexpected eof when parsing B.
  EXPECT_THAT(ColorParser::ParseString("lab(50% 10)"),
              ParseErrorIs("Unexpected EOF when parsing function 'lab'"));

  // Extra tokens after the optional alpha.
  EXPECT_THAT(ColorParser::ParseString("lab(50% 0 0 / 0.5 extra)"),
              ParseErrorIs("Additional tokens when parsing function 'lab'"));
  // Missing slash before alpha
  EXPECT_THAT(ColorParser::ParseString("lab(50% 0 0 0.5)"),
              ParseErrorIs("Missing delimiter for alpha when parsing function 'lab'"));
  // Invalid alpha value
  EXPECT_THAT(ColorParser::ParseString("lab(50% 0 0 / invalid)"),
              ParseErrorIs("Unexpected alpha value"));
}

TEST(ColorParser, Lch) {
  // Valid lch() parsing
  // Mid gray (L=50%, C=0)
  EXPECT_THAT(ColorParser::ParseString("lch(50% 0 0)"),
              ParseResultIs(Color(RGBA(119, 119, 119, 255))));
  EXPECT_THAT(ColorParser::ParseString("lch(50 0 0)"),
              ParseResultIs(Color(RGBA(119, 119, 119, 255))));
  // Red color
  EXPECT_THAT(ColorParser::ParseString("lch(54.29% 106.84 40.86)"),
              ParseResultIs(Color(RGBA(255, 0, 0, 255))));
  // With alpha value
  EXPECT_THAT(ColorParser::ParseString("lch(50% 0 0 / 0.5)"),
              ParseResultIs(Color(RGBA(119, 119, 119, 128))));
  EXPECT_THAT(ColorParser::ParseString("lch(50% 0 0 / 50%)"),
              ParseResultIs(Color(RGBA(119, 119, 119, 128))));
  // Clamping L below 0%
  EXPECT_THAT(ColorParser::ParseString("lch(-10% 0 0)"), ParseResultIs(Color(RGBA(0, 0, 0, 255))));
  EXPECT_THAT(ColorParser::ParseString("lch(-10 0 0)"), ParseResultIs(Color(RGBA(0, 0, 0, 255))));
  // Clamping L above 100%
  EXPECT_THAT(ColorParser::ParseString("lch(110% 0 0)"),
              ParseResultIs(Color(RGBA(255, 255, 255, 255))));
  EXPECT_THAT(ColorParser::ParseString("lch(110 0 0)"),
              ParseResultIs(Color(RGBA(255, 255, 255, 255))));
  // Negative chroma clamped to 0
  EXPECT_THAT(ColorParser::ParseString("lch(50% -10 30)"),
              ParseResultIs(Color(RGBA(119, 119, 119, 255))));
  // Hue angle normalization
  EXPECT_THAT(ColorParser::ParseString("lch(50% 50 -30deg)"),
              ParseResultIs(Color(RGBA(173, 87, 163, 255))));

  // Chroma as a percentage
  EXPECT_THAT(ColorParser::ParseString("lch(50% 50% 30)"),
              ParseResultIs(Color(RGBA(219, 50, 60, 255))));
  EXPECT_THAT(ColorParser::ParseString("lch(50% 100% 30)"),
              ParseResultIs(Color(RGBA(248, 0, 71, 255))));
  EXPECT_THAT(ColorParser::ParseString("lch(50% 0% 30)"),
              ParseResultIs(Color(RGBA(119, 119, 119, 255))));

  // Chroma has no upper limit, and negative chroma is zero.
  EXPECT_THAT(ColorParser::ParseString("lch(50% 110% 30)"),
              ParseResultIs(Color(RGBA(250, 0, 77, 255))));
  EXPECT_THAT(ColorParser::ParseString("lch(50 165 30)"),
              ParseResultIs(Color(RGBA(250, 0, 77, 255))));
  EXPECT_THAT(ColorParser::ParseString("lch(50% -10% 30)"),
              ParseResultIs(Color(RGBA(119, 119, 119, 255))));
}

TEST(ColorParser, LchErrors) {
  // Unexpected eof when parsing L.
  EXPECT_THAT(ColorParser::ParseString("lch()"),
              ParseErrorIs("Unexpected EOF when parsing function 'lch'"));
  // Invalid L token: not a Number or Percentage.
  EXPECT_THAT(ColorParser::ParseString("lch(foo 10 20)"),
              ParseErrorIs("Unexpected token when parsing function 'lch'"));

  // Invalid C token.
  EXPECT_THAT(ColorParser::ParseString("lch(50% foo 20)"),
              ParseErrorIs("Unexpected token when parsing function 'lch'"));
  // Unexpected eof when parsing C.
  EXPECT_THAT(ColorParser::ParseString("lch(50%)"),
              ParseErrorIs("Unexpected EOF when parsing function 'lch'"));

  // Invalid H token.
  EXPECT_THAT(ColorParser::ParseString("lch(50% 10 foo)"),
              ParseErrorIs("Unexpected token when parsing angle"));
  // Unexpected eof when parsing H.
  EXPECT_THAT(ColorParser::ParseString("lch(50% 10)"),
              ParseErrorIs("Unexpected EOF when parsing function 'lch'"));

  // Extra tokens after the optional alpha.
  EXPECT_THAT(ColorParser::ParseString("lch(50% 0 0 / 0.5 extra)"),
              ParseErrorIs("Additional tokens when parsing function 'lch'"));
  // Missing slash before alpha
  EXPECT_THAT(ColorParser::ParseString("lch(50% 0 0 0.5)"),
              ParseErrorIs("Missing delimiter for alpha when parsing function 'lch'"));
  // Invalid alpha value
  EXPECT_THAT(ColorParser::ParseString("lch(50% 0 0 / invalid)"),
              ParseErrorIs("Unexpected alpha value"));
}

TEST(ColorParser, Oklab) {
  const Color expected(RGBA(0x76, 0x54, 0xCD, 255));
  EXPECT_THAT(ColorParser::ParseString("oklab(54.43237% 0.0681665 -0.1656703)"),
              ParseResultIs(expected));
  EXPECT_THAT(ColorParser::ParseString("oklab(0.5443237 0.0681665 -0.1656703)"),
              ParseResultIs(expected));
  EXPECT_THAT(ColorParser::ParseString("OKLab(0.5443237 17.041625% -41.417575%)"),
              ParseResultIs(expected));
  EXPECT_THAT(ColorParser::ParseString("oklab(calc(0.5443237 * 1) 0.0681665 -0.1656703 / 50%)"),
              ParseResultIs(Color(RGBA(0x76, 0x54, 0xCD, 128))));

  // Lightness is clamped to [0, 1], and its ends are black and white whatever the chroma is.
  for (const std::string_view input : {"oklab(0 0 0)", "oklab(-1 0.1 0.1)", "oklab(0% 0.2 0)"}) {
    SCOPED_TRACE(input);
    EXPECT_THAT(ColorParser::ParseString(input), ParseResultIs(Color(RGBA(0, 0, 0, 255))));
  }
  for (const std::string_view input :
       {"oklab(1 0 0)", "oklab(100% 0 0)", "oklab(2 0.1 0.1)", "oklab(150% 0.1 0)"}) {
    SCOPED_TRACE(input);
    EXPECT_THAT(ColorParser::ParseString(input), ParseResultIs(Color(RGBA(255, 255, 255, 255))));
  }
}

TEST(ColorParser, Oklch) {
  const Color expected(RGBA(0x33, 0x93, 0x77, 255));
  for (const std::string_view input : {
           "oklch(0.6 0.1 170)",
           "oklch(60% 25% 170)",
           "oklch(60% 0.1 170deg)",
           "oklch(0.6 0.1 -190deg)",
           "oklch(0.6 0.1 530)",
           "oklch(0.6 0.1 188.888888889grad)",
           "oklch(0.6 0.1 2.96705972839rad)",
           "oklch(0.6 0.1 0.472222222222turn)",
           "oklch(0.6 0.1 calc(85deg * 2) / 100%)",
       }) {
    SCOPED_TRACE(input);
    EXPECT_THAT(ColorParser::ParseString(input), ParseResultIs(expected));
  }

  // Negative chroma is zero.
  EXPECT_THAT(ColorParser::ParseString("oklch(0.6 -0.1 170)"),
              ParseResultIs(Color(RGBA(128, 128, 128, 255))));
  // Chroma has no upper limit, and is reduced to fit sRGB.
  EXPECT_THAT(ColorParser::ParseString("oklch(0.6 100% 170)"),
              ParseResultIs(Color(RGBA(0, 154, 115, 255))));
  EXPECT_THAT(ColorParser::ParseString("oklch(0.7 110% 30)"),
              ParseResultIs(Color(RGBA(255, 88, 67, 255))));
}

TEST(ColorParser, ColorFunction) {
  const Color expected(RGBA(0x33, 0x93, 0x77, 255));
  for (const std::string_view input : {
           "color(srgb 0.198349 0.577612 0.46663)",
           "color(srgb 19.8349% 57.7612% 46.663%)",
           "color(srgb 19.8349% 0.577612 46.663% / 1)",
           "color(srgb-linear 0.0325927 0.293038 0.1844439)",
           "color(display-p3 0.3110533 0.5697676 0.4727867)",
           "COLOR(Display-P3 0.3110533 0.5697676 0.4727867)",
           "color(a98-rgb 0.3616266 0.5722774 0.4687185)",
           "color(prophoto-rgb 0.3353498 0.4775274 0.4028578)",
           "color(rec2020 0.4203502 0.5829114 0.5022449)",
           "color(xyz 0.1515153 0.2298175 0.2108785)",
           "color(xyz-d50 0.1534665 0.2285077 0.1606136)",
           "color(xyz-d65 0.1515153 0.2298175 0.2108785)",
           "color(xyz-d65 calc(0.1515153) 22.98175% 0.2108785)",
       }) {
    SCOPED_TRACE(input);
    EXPECT_THAT(ColorParser::ParseString(input), ParseResultIs(expected));
  }

  // CSS Color 4 gives this pair as equal.
  EXPECT_THAT(ColorParser::ParseString("color(display-p3 0.591 0.123 0.264)"),
              ParseResultIs(Color(RGBA(165, 5, 66, 255))));
  EXPECT_THAT(ColorParser::ParseString("color(display-p3-linear 0.3081 0.014 0.0567)"),
              ParseResultIs(Color(RGBA(165, 5, 66, 255))));

  EXPECT_THAT(ColorParser::ParseString("color(srgb 1 0 0 / 0.5)"),
              ParseResultIs(Color(RGBA(255, 0, 0, 128))));
  EXPECT_THAT(ColorParser::ParseString("color(display-p3 0 1 0)"),
              ParseResultIs(Color(RGBA(0, 251, 41, 255))));
}

TEST(ColorParser, ColorFunctionErrors) {
  EXPECT_THAT(ColorParser::ParseString("color()"),
              ParseErrorIs("Unexpected EOF when parsing function 'color'"));
  EXPECT_THAT(ColorParser::ParseString("color(1,2,3)"),
              ParseErrorIs("Unexpected token when parsing function 'color'"));
  EXPECT_THAT(ColorParser::ParseString("color(1 2 3)"),
              ParseErrorIs("Unexpected token when parsing function 'color'"));
  for (const std::string_view space :
       {"unknown", "none", "lab", "from", "--custom", "rec2100-pq"}) {
    SCOPED_TRACE(space);
    EXPECT_THAT(ColorParser::ParseString("color(" + std::string(space) + " 1 1 1)"),
                ParseErrorIs("Unknown color space '" + std::string(space) + "'"));
  }
  EXPECT_THAT(ColorParser::ParseString("color(srgb)"),
              ParseErrorIs("Unexpected EOF when parsing function 'color'"));
  EXPECT_THAT(ColorParser::ParseString("color(srgb 1 1)"),
              ParseErrorIs("Unexpected EOF when parsing function 'color'"));
  EXPECT_THAT(ColorParser::ParseString("color(srgb 1, 1, 1)"),
              ParseErrorIs("Unexpected token when parsing function 'color'"));
  EXPECT_THAT(ColorParser::ParseString("color(srgb 1 1 1deg)"),
              ParseErrorIs("Unexpected token when parsing function 'color'"));
  EXPECT_THAT(ColorParser::ParseString("color(srgb 1 1 1 1)"),
              ParseErrorIs("Missing delimiter for alpha when parsing function 'color'"));
  EXPECT_THAT(ColorParser::ParseString("color(srgb 1 1 1 / 1 1)"),
              ParseErrorIs("Additional tokens when parsing function 'color'"));
  EXPECT_THAT(ColorParser::ParseString("color(srgb 1 1 1 / 1deg)"),
              ParseErrorIs("Unexpected alpha value"));
}

TEST(ColorParser, OklabAndOklchErrors) {
  for (const std::string_view name : {"oklab", "oklch"}) {
    SCOPED_TRACE(name);
    const auto parse = [name](std::string_view parameters) {
      return ColorParser::ParseString(std::string(name) + "(" + std::string(parameters) + ")");
    };
    const std::string unexpectedToken =
        "Unexpected token when parsing function '" + std::string(name) + "'";
    EXPECT_THAT(parse("0.5 0.1"),
                ParseErrorIs("Unexpected EOF when parsing function '" + std::string(name) + "'"));
    EXPECT_THAT(parse("0.5, 0.1, 0.1"), ParseErrorIs(unexpectedToken));
    EXPECT_THAT(parse("0.5deg 0.1 0.1"), ParseErrorIs(unexpectedToken));
    EXPECT_THAT(parse("0.5 0.1 0.1 0.5"),
                ParseErrorIs("Missing delimiter for alpha when parsing function '" +
                             std::string(name) + "'"));
  }
  EXPECT_THAT(ColorParser::ParseString("oklch(0.5 0.1 10%)"),
              ParseErrorIs("Unexpected token when parsing angle"));
  EXPECT_THAT(ColorParser::ParseString("oklab(0.5 0.1 10deg)"),
              ParseErrorIs("Unexpected token when parsing function 'oklab'"));
}

TEST(ColorParser, ModernSyntaxMixesNumbersAndPercentages) {
  EXPECT_THAT(ColorParser::ParseString("rgb(255 50% 0)"),
              ParseResultIs(Color(RGBA(255, 128, 0, 255))));
  EXPECT_THAT(ColorParser::ParseString("rgb(20% 128 50% / 0.5)"),
              ParseResultIs(Color(RGBA(51, 128, 128, 128))));
  EXPECT_THAT(ColorParser::ParseString("hsl(120 100 50)"),
              ParseResultIs(Color(RGBA(0, 255, 0, 255))));
  EXPECT_THAT(ColorParser::ParseString("hsla(120 100% 50)"),
              ParseResultIs(Color(RGBA(0, 255, 0, 255))));
  EXPECT_THAT(ColorParser::ParseString("hwb(30 20 40%)"),
              ParseResultIs(Color(RGBA(153, 102, 51, 255))));
  EXPECT_THAT(ColorParser::ParseString("hwb(30 20% 40)"),
              ParseResultIs(Color(RGBA(153, 102, 51, 255))));
}

// A missing component is zero when it is drawn.
TEST(ColorParser, NoneIsZeroInTheModernSyntax) {
  for (const auto& [input, zeros] : std::vector<std::pair<std::string_view, std::string_view>>{
           {"rgb(none 50% 100)", "rgb(0 50% 100)"},
           {"rgb(10 none none)", "rgb(10 0 0)"},
           {"rgb(NONE none none / None)", "rgb(0 0 0 / 0)"},
           {"rgba(1 2 3 / none)", "rgba(1 2 3 / 0)"},
           {"hsl(none 100% 50%)", "hsl(0 100% 50%)"},
           {"hsl(120 none 50%)", "hsl(120 0% 50%)"},
           {"hsl(120 100% none / none)", "hsl(120 100% 0% / 0)"},
           {"hwb(none 10% 20%)", "hwb(0 10% 20%)"},
           {"hwb(120 none none / none)", "hwb(120 0% 0% / 0)"},
           {"lab(none 20 30)", "lab(0 20 30)"},
           {"lab(50 none 30 / none)", "lab(50 0 30 / 0)"},
           {"lch(50 none none)", "lch(50 0 0)"},
           {"lch(50 50 none / 0.5)", "lch(50 50 0 / 0.5)"},
           {"oklab(0.5 none 0.1)", "oklab(0.5 0 0.1)"},
           {"oklch(0.6 0.1 none / none)", "oklch(0.6 0.1 0 / 0)"},
           {"color(srgb none 0.5 1)", "color(srgb 0 0.5 1)"},
           {"color(xyz 0.1 none 0.2 / none)", "color(xyz 0.1 0 0.2 / 0)"},
       }) {
    SCOPED_TRACE(input);
    const auto expected = ColorParser::ParseString(zeros);
    ASSERT_THAT(expected, NoParseError());
    EXPECT_THAT(ColorParser::ParseString(input), ParseResultIs(expected.result()));
  }
}

TEST(ColorParser, NoneIsInvalidInTheLegacySyntax) {
  EXPECT_THAT(ColorParser::ParseString("rgb(none, 1, 2)"),
              ParseErrorIs("'none' is not allowed with commas in function 'rgb'"));
  EXPECT_THAT(ColorParser::ParseString("hsl(none, 1%, 2%)"),
              ParseErrorIs("'none' is not allowed with commas in function 'hsl'"));
  EXPECT_THAT(ColorParser::ParseString("rgb(1, none, 2)"),
              ParseErrorIs("Unexpected token when parsing function 'rgb'"));
  EXPECT_THAT(ColorParser::ParseString("rgb(1%, 2%, none)"),
              ParseErrorIs("Unexpected token when parsing function 'rgb'"));
  EXPECT_THAT(ColorParser::ParseString("hsl(1, none, 2%)"),
              ParseErrorIs("Unexpected token when parsing function 'hsl'"));
  EXPECT_THAT(ColorParser::ParseString("rgb(1, 2, 3, none)"),
              ParseErrorIs("Unexpected alpha value"));
  EXPECT_THAT(ColorParser::ParseString("hsla(1, 2%, 3%, none)"),
              ParseErrorIs("Unexpected alpha value"));
}

// At full lightness a chroma does not tint the color, as web-platform-tests css/css-color/lch-009
// and oklch-009 require.
TEST(ColorParser, FullLightnessIsWhite) {
  for (const std::string_view input :
       {"lch(100% 110 60)", "oklch(100% 110 60)", "lab(100 110 60)", "lab(150 150 20)"}) {
    SCOPED_TRACE(input);
    EXPECT_THAT(ColorParser::ParseString(input), ParseResultIs(Color(RGBA(255, 255, 255, 255))));
  }
}

// The Oklab lightness of these Lab colors is not 0 or 1, so gamut mapping alone would tint them.
TEST(ColorParser, FullAndZeroLightnessIgnoreHueAndChroma) {
  for (const std::string_view name : {"lch", "oklch"}) {
    for (int hue = 0; hue < 360; hue += 10) {
      for (const std::string_view chroma : {"5%", "70%", "200%"}) {
        const std::string rest = " " + std::string(chroma) + " " + std::to_string(hue) + ")";
        SCOPED_TRACE(std::string(name) + rest);
        const std::string function = std::string(name) + "(";
        for (const std::string_view lightness : {"100%", "120%"}) {
          EXPECT_THAT(ColorParser::ParseString(function + std::string(lightness) + rest),
                      ParseResultIs(Color(RGBA(255, 255, 255, 255))));
        }
        for (const std::string_view lightness : {"0%", "-20%", "none"}) {
          EXPECT_THAT(ColorParser::ParseString(function + std::string(lightness) + rest),
                      ParseResultIs(Color(RGBA(0, 0, 0, 255))));
        }
      }
    }
  }
  EXPECT_THAT(ColorParser::ParseString("lch(100% 100 190)"),
              ParseResultIs(Color(RGBA(255, 255, 255, 255))));
  EXPECT_THAT(ColorParser::ParseString("lab(100 -100 -20 / 0.5)"),
              ParseResultIs(Color(RGBA(255, 255, 255, 128))));
  EXPECT_THAT(ColorParser::ParseString("lab(0 100 -100)"),
              ParseResultIs(Color(RGBA(0, 0, 0, 255))));
}

TEST(ColorParser, LargeFractionPercentage) {
  // "rgb(59.60784313725490196078431372549%,98.431372549019607843137254901961%,59.60784313725490196078431372549%)"
  // should parse to ~#98FB98 (152, 251, 152).
  // Make sure the parser doesn't truncate incorrectly or overflow
  // and ends up black (0,0,0). We expect "PaleGreen".

  EXPECT_THAT(ColorParser::ParseString("rgb(59.60784313725490196078431372549%,"
                                       "98.431372549019607843137254901961%,"
                                       "59.60784313725490196078431372549%)"),
              ParseResultIs(Color(RGBA(152, 251, 152, 255))));
}

// Color names are lowercased with ASCII-only folding, so the diagnostic shows the authored bytes.
TEST(ColorParser, InvalidNameDiagnosticKeepsNonAsciiBytesInEveryLocale) {
  ForEachCtypeLocaleForTesting([] {
    EXPECT_THAT(ColorParser::ParseString("\xC3\x89RED"),
                ParseErrorIs("Invalid color '\xC3\x89red'"));
  });
}

TEST(ColorParser, OutOfRangeAndOverflowedHueNormalizesToZeroDegrees) {
  for (const std::string_view input : {
           "hsl(1e999 100% 50%)",
           "hsl(-1e999 100% 50%)",
           "hsl(1e999deg 100% 50%)",
           "hsl(-1e999deg 100% 50%)",
           "hsl(1e999grad 100% 50%)",
           "hsl(-1e999grad 100% 50%)",
           "hsl(1e300 100% 50%)",
           "hsl(1.5097556275254507e301 100% 50%)",
           "hsl(calc(1e308 * 10) 100% 50%)",
           "hsl(calc(1e308deg * 10) 100% 50%)",
           "hsl(calc(infinity * 1deg) 100% 50%)",
           "hsl(calc(-infinity * 1deg) 100% 50%)",
           "hsl(1e307turn 100% 50%)",
           "hsl(-1e307turn 100% 50%)",
           "hsl(1e308rad 100% 50%)",
           "hsl(-1e308rad 100% 50%)",
       }) {
    SCOPED_TRACE(input);
    const auto parsed = ColorParser::ParseString(input);
    ASSERT_THAT(parsed, ParseResultIs(Color(RGBA(255, 0, 0, 255))));
    EXPECT_THAT(parsed.result().asRGBA(), Eq(RGBA(255, 0, 0, 255)));
  }

  for (const std::string_view input : {
           "hwb(1e999 10% 10%)",
           "hwb(-1e999 10% 10%)",
           "hwb(1e307turn 10% 10%)",
           "hwb(-1e307turn 10% 10%)",
           "hwb(1e308rad 10% 10%)",
           "hwb(-1e308rad 10% 10%)",
       }) {
    SCOPED_TRACE(input);
    EXPECT_THAT(ColorParser::ParseString(input), ParseResultIs(Color(RGBA(230, 26, 26, 255))));
  }

  for (const std::string_view input : {
           "lch(50 50 1e999)",
           "lch(50 50 -1e999)",
           "lch(50 50 1e307turn)",
           "lch(50 50 -1e307turn)",
           "lch(50 50 1e308rad)",
           "lch(50 50 -1e308rad)",
       }) {
    SCOPED_TRACE(input);
    EXPECT_THAT(ColorParser::ParseString(input), ParseResultIs(Color(RGBA(193, 78, 121, 255))));
  }

  EXPECT_THAT(ColorParser::ParseString("rgb(1e999 -1e999 1e999 / 1e999)"),
              ParseResultIs(Color(RGBA(255, 0, 255, 255))));
  EXPECT_THAT(ColorParser::ParseString("rgb(1e999% -1e999% 0% / -1e999%)"),
              ParseResultIs(Color(RGBA(255, 0, 0, 0))));
  // The Oklab lightness of these colors is far below 0 or above 1, so they are black or white.
  for (const std::string_view input : {
           "lab(50 -1e999 0)",
           "lab(50 -1e40 0)",
           "lch(50 1e120 180.00000000001deg)",
           "color(srgb -1e999 -1e999 -1e999)",
           "color(xyz -1e308 -1e308 -1e308)",
       }) {
    SCOPED_TRACE(input);
    EXPECT_THAT(ColorParser::ParseString(input), ParseResultIs(Color(RGBA(0, 0, 0, 255))));
  }
  for (const std::string_view input : {
           "lab(50 1e999 -1e999)",
           "lch(50 1e999 0)",
           "lch(50 1e308 0)",
           "color(srgb 1e999 1e999 1e999)",
           "color(prophoto-rgb 1e308 1e308 1e308)",
       }) {
    SCOPED_TRACE(input);
    EXPECT_THAT(ColorParser::ParseString(input), ParseResultIs(Color(RGBA(255, 255, 255, 255))));
  }
}

// Limiting an infinite chroma keeps the lightness and hue, so gamut mapping gives the same color.
TEST(ColorParser, InfiniteOklchChromaKeepsLightnessAndHue) {
  const auto expected = ColorParser::ParseString("oklch(0.7 0.9 30)");
  ASSERT_THAT(expected, ParseResultIs(Color(RGBA(255, 88, 67, 255))));
  for (const std::string_view input :
       {"oklch(0.7 1e999 30)", "oklch(0.7 1e20% 30)", "oklch(0.7 calc(infinity) 30)"}) {
    SCOPED_TRACE(input);
    EXPECT_THAT(ColorParser::ParseString(input), ParseResultIs(expected.result()));
  }
}

TEST(ColorParser, SyntheticNonFiniteComponentValuesClampWithoutNan) {
  const double inf = std::numeric_limits<double>::infinity();
  const double nan = std::numeric_limits<double>::quiet_NaN();

  const auto makeNumber = [](double value) {
    return ComponentValue(Token(Token::Number(value, RcString(), NumberType::Number), 0));
  };
  const auto makePercentage = [](double value) {
    return ComponentValue(Token(Token::Percentage(value, RcString(), NumberType::Number), 0));
  };
  const auto makeFunction = [](std::string_view name, std::vector<ComponentValue> values) {
    Function fn{RcString(name), FileOffset::Offset(0)};
    fn.values = std::move(values);
    std::vector<ComponentValue> list;
    list.emplace_back(std::move(fn));
    return list;
  };

  EXPECT_THAT(ColorParser::Parse(
                  makeFunction("lab", {makeNumber(50.0), makeNumber(-inf), makeNumber(0.0)})),
              ParseResultIs(Color(RGBA(0, 0, 0, 255))));
  EXPECT_THAT(
      ColorParser::Parse(makeFunction("lab", {makeNumber(50.0), makeNumber(inf), makeNumber(0.0)})),
      ParseResultIs(Color(RGBA(255, 255, 255, 255))));
  EXPECT_THAT(ColorParser::Parse(
                  makeFunction("lab", {makeNumber(50.0), makeNumber(inf), makeNumber(-inf)})),
              ParseResultIs(Color(RGBA(255, 255, 255, 255))));
  EXPECT_THAT(
      ColorParser::Parse(makeFunction("lab", {makeNumber(50.0), makeNumber(nan), makeNumber(nan)})),
      ParseResultIs(ColorParser::ParseString("lab(50 0 0)").result()));

  EXPECT_THAT(ColorParser::Parse(makeFunction(
                  "hsl", {makeNumber(inf), makePercentage(100.0), makePercentage(50.0)})),
              ParseResultIs(Color(RGBA(255, 0, 0, 255))));
  EXPECT_THAT(ColorParser::Parse(makeFunction(
                  "hsl", {makeNumber(nan), makePercentage(100.0), makePercentage(50.0)})),
              ParseResultIs(Color(RGBA(255, 0, 0, 255))));
  EXPECT_THAT(
      ColorParser::Parse(makeFunction("lch", {makeNumber(50.0), makeNumber(inf), makeNumber(inf)})),
      ParseResultIs(Color(RGBA(255, 255, 255, 255))));
}

TEST(ColorParser, SteppedHueIsComputedInDegrees) {
  const auto color = ColorParser::ParseString("hsl(mod(60deg, 20deg) 100% 50%)");
  ASSERT_THAT(color, NoParseError());
  EXPECT_THAT(color.result().asRGBA(), Eq(RGBA(255, 0, 0, 255)));
}

}  // namespace donner::css::parser
