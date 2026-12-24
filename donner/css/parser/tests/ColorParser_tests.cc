#include "donner/css/parser/ColorParser.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <limits>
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
  EXPECT_THAT(ColorParser::ParseString("color(1,2,3)"), ParseErrorIs("Not implemented"));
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
              ParseResultIs(Color(RGBA(51, 26, 13, 127))));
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
              ParseResultIs(Color(RGBA(127, 77, 26, 255))));
  EXPECT_THAT(ColorParser::ParseString("rgb( 5% 10% 20% )"),
              ParseResultIs(Color(RGBA(13, 26, 51, 255))));

  EXPECT_THAT(ColorParser::ParseString("rgb( 1%, 10%, 30%, 80% )"),
              ParseResultIs(Color(RGBA(3, 26, 77, 204))));
  EXPECT_THAT(ColorParser::ParseString("rgb(20% 10% 5% / 50%)"),
              ParseResultIs(Color(RGBA(51, 26, 13, 127))));

  // Without spacing
  EXPECT_THAT(ColorParser::ParseString("rgb(1%,10%,30%,80%)"),
              ParseResultIs(Color(RGBA(3, 26, 77, 204))));
  EXPECT_THAT(ColorParser::ParseString("rgb(20%10%5%/50%)"),
              ParseResultIs(Color(RGBA(51, 26, 13, 127))));
}

TEST(ColorParser, RgbErrors) {
  EXPECT_THAT(ColorParser::ParseString("rgb(1)"),
              ParseErrorIs("Unexpected EOF when parsing function 'rgb'"));
  EXPECT_THAT(ColorParser::ParseString("rgb(1%)"),
              ParseErrorIs("Unexpected EOF when parsing function 'rgb'"));
  EXPECT_THAT(ColorParser::ParseString("rgb(invalid)"),
              ParseErrorIs("Unexpected token when parsing function 'rgb'"));
  EXPECT_THAT(ColorParser::ParseString("rgb(1 2%)"),
              ParseErrorIs("Unexpected token when parsing function 'rgb'"));
  EXPECT_THAT(ColorParser::ParseString("rgb(1 2 3%)"),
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
              ParseResultIs(Color(HSLA(0.0f, 0.5f, 0.1f, 255))));
  EXPECT_THAT(ColorParser::ParseString("hsl(  180deg, 50%, 50%  )"),
              ParseResultIs(Color(HSLA(180.0f, 0.5f, 0.5f, 255))));
  EXPECT_THAT(ColorParser::ParseString("hsl(3.14159265359rad 50% 50%)"),
              ParseResultIs(Color(HSLA(180.0f, 0.5f, 0.5f, 255))));

  // hsla is an alias for hsl.
  EXPECT_THAT(ColorParser::ParseString("hsla(180deg 50% 50%)"),
              ParseResultIs(Color(HSLA(180.0f, 0.5f, 0.5f, 255))));

  // Errors if commas are inconsistent.
  EXPECT_THAT(ColorParser::ParseString("hsl(3deg 4%, 5%)"),
              ParseErrorIs("Unexpected token when parsing function 'hsl'"));
  EXPECT_THAT(ColorParser::ParseString("hsla(0, 4% 5%)"),
              ParseErrorIs("Missing comma when parsing function 'hsla'"));

  // With alpha.
  EXPECT_THAT(ColorParser::ParseString("hsl(1, 2%, 3%, 0.04)"),
              ParseResultIs(Color(HSLA(1.0f, 0.02f, 0.03f, 10))));
  EXPECT_THAT(ColorParser::ParseString("hsla(5grad 6% 7% / 8%)"),
              ParseResultIs(Color(HSLA(4.5f, 0.06f, 0.07f, 20))));

  // Invalid alpha.
  EXPECT_THAT(ColorParser::ParseString("hsla(5grad 6% 7% / 30mm)"),
              ParseErrorIs("Unexpected alpha value"));

  // Without spacing.
  EXPECT_THAT(ColorParser::ParseString("hsl(1deg,2%,3%,0.04)"),
              ParseResultIs(Color(HSLA(1.0f, 0.02f, 0.03f, 10))));
  // Space after 'deg' is required to separate the token.
  EXPECT_THAT(ColorParser::ParseString("hsla(5deg 6%7%/8%)"),
              ParseResultIs(Color(HSLA(5.0f, 0.06f, 0.07f, 20))));
}

TEST(ColorParser, HslHues) {
  // All units.
  EXPECT_THAT(ColorParser::ParseString("hsl(0 50% 10%)"),
              ParseResultIs(Color(HSLA(0.0f, 0.5f, 0.1f, 255))));
  EXPECT_THAT(ColorParser::ParseString("hsl(270deg 60% 50%)"),
              ParseResultIs(Color(HSLA(270.0f, 0.6f, 0.5f, 255))));
  EXPECT_THAT(ColorParser::ParseString("hsla(800grad 40% 30%)"),
              ParseResultIs(Color(HSLA(0.0f, 0.4f, 0.3f, 255))));
  EXPECT_THAT(ColorParser::ParseString("hsla(0.9turn 30% 80%)"),
              ParseResultIs(Color(HSLA(324.0f, 0.3f, 0.8f, 255))));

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
              ParseErrorIs("Unexpected token when parsing function 'hsl'"));
  EXPECT_THAT(ColorParser::ParseString("hsla(1 2% 3)"),
              ParseErrorIs("Unexpected token when parsing function 'hsla'"));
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
              ParseResultIs(Color(RGBA(0, 195, 255, 255))));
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

  // Inconsistent commas
  EXPECT_THAT(ColorParser::ParseString("hwb(120, 0% 0% 0%)"),
              ParseErrorIs("Missing comma when parsing function 'hwb'"));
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
              ParseResultIs(Color(RGBA(119, 119, 119, 127))));
  // Percentages for a and b
  EXPECT_THAT(ColorParser::ParseString("lab(50% 20% -40%)"),
              ParseResultIs(Color(RGBA(122, 106, 205, 255))));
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
              ParseResultIs(Color(RGBA(119, 119, 119, 127))));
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
              ParseResultIs(Color(RGBA(255, 0, 17, 255))));
  EXPECT_THAT(ColorParser::ParseString("lch(50% 0% 30)"),
              ParseResultIs(Color(RGBA(119, 119, 119, 255))));

  // Clamping chroms percentages
  EXPECT_THAT(ColorParser::ParseString("lch(50% 110% 30)"),
              ParseResultIs(Color(RGBA(255, 0, 17, 255))));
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
    ASSERT_THAT(parsed, ParseResultIs(Color(HSLA(0.0f, 1.0f, 0.5f, 255))));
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
  EXPECT_THAT(ColorParser::ParseString("lab(50 -1e999 0)"),
              ParseResultIs(Color(RGBA(0, 255, 0, 255))));
  EXPECT_THAT(ColorParser::ParseString("lab(50 -1e100 -1e40)"),
              ParseResultIs(Color(RGBA(0, 255, 255, 255))));
  EXPECT_THAT(ColorParser::ParseString("lab(50 -1e305 -1e200)"),
              ParseResultIs(Color(RGBA(0, 255, 255, 255))));
  EXPECT_THAT(ColorParser::ParseString("lab(50 -1e305 -1e50)"),
              ParseResultIs(Color(RGBA(0, 255, 0, 255))));
  EXPECT_THAT(ColorParser::ParseString("lab(50 1e999 -1e999)"),
              ParseResultIs(Color(RGBA(0, 0, 255, 255))));
  EXPECT_THAT(ColorParser::ParseString("lch(50 1e999 0)"),
              ParseResultIs(Color(RGBA(255, 0, 255, 255))));
  EXPECT_THAT(ColorParser::ParseString("lch(50 1e120 180.00000000001deg)"),
              ParseResultIs(Color(RGBA(0, 255, 255, 255))));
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
              ParseResultIs(Color(RGBA(0, 255, 0, 255))));
  EXPECT_THAT(
      ColorParser::Parse(makeFunction("lab", {makeNumber(50.0), makeNumber(inf), makeNumber(0.0)})),
      ParseResultIs(Color(RGBA(255, 0, 255, 255))));
  EXPECT_THAT(ColorParser::Parse(
                  makeFunction("lab", {makeNumber(50.0), makeNumber(inf), makeNumber(-inf)})),
              ParseResultIs(Color(RGBA(0, 0, 255, 255))));
  EXPECT_THAT(
      ColorParser::Parse(makeFunction("lab", {makeNumber(50.0), makeNumber(nan), makeNumber(nan)})),
      ParseResultIs(ColorParser::ParseString("lab(50 0 0)").result()));

  EXPECT_THAT(ColorParser::Parse(makeFunction(
                  "hsl", {makeNumber(inf), makePercentage(100.0), makePercentage(50.0)})),
              ParseResultIs(Color(HSLA(0.0f, 1.0f, 0.5f, 255))));
  EXPECT_THAT(ColorParser::Parse(makeFunction(
                  "hsl", {makeNumber(nan), makePercentage(100.0), makePercentage(50.0)})),
              ParseResultIs(Color(HSLA(0.0f, 1.0f, 0.5f, 255))));
  EXPECT_THAT(
      ColorParser::Parse(makeFunction("lch", {makeNumber(50.0), makeNumber(inf), makeNumber(inf)})),
      ParseResultIs(Color(RGBA(255, 0, 255, 255))));
}

TEST(ColorParser, SteppedHueIsComputedInDegrees) {
  const auto color = ColorParser::ParseString("hsl(mod(60deg, 20deg) 100% 50%)");
  ASSERT_THAT(color, NoParseError());
  EXPECT_THAT(color.result().asRGBA(), Eq(RGBA(255, 0, 0, 255)));
}

}  // namespace donner::css::parser
