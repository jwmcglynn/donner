#include "donner/svg/parser/CssTransformParser.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <cmath>
#include <limits>

#include "donner/base/tests/BaseTestUtils.h"
#include "donner/base/tests/ParseResultTestUtils.h"
#include "donner/css/parser/ValueParser.h"
#include "donner/svg/parser/TransformParser.h"

namespace donner::svg::parser {

namespace {

constexpr double kInvSqrt2 = MathConstants<double>::kInvSqrt2;

ParseResult<Transform2d> parseAsCss(std::string_view str) {
  const std::vector<css::ComponentValue> components = css::parser::ValueParser::Parse(str);
  auto cssTransformResult = parser::CssTransformParser::Parse(components);
  if (cssTransformResult.hasError()) {
    return std::move(cssTransformResult.error());
  }

  return cssTransformResult.result().compute(Box2d(Vector2d(0, 0), Vector2d(800, 600)),
                                             FontMetrics());
}

}  // namespace

TEST(TransformParserCss, Empty) {
  EXPECT_THAT(parseAsCss(""), ParseResultIs(TransformIsIdentity()));
  EXPECT_THAT(parseAsCss(" \t\r\n "), ParseResultIs(TransformIsIdentity()));
}

TEST(TransformParserCss, None) {
  EXPECT_THAT(parseAsCss("none"), ParseResultIs(TransformIsIdentity()));
  EXPECT_THAT(parseAsCss(" \t none \r\n "), ParseResultIs(TransformIsIdentity()));
  EXPECT_THAT(parseAsCss("NONE"), ParseResultIs(TransformIsIdentity()));
  EXPECT_THAT(parseAsCss("NoNe"), ParseResultIs(TransformIsIdentity()));

  EXPECT_THAT(parseAsCss("none rotate(45deg)"), ParseErrorIs("Unexpected tokens after 'none'"));
  EXPECT_THAT(parseAsCss("none none"), ParseErrorIs("Unexpected tokens after 'none'"));
  EXPECT_THAT(parseAsCss("none, "), ParseErrorIs("Unexpected tokens after 'none'"));
  EXPECT_THAT(parseAsCss("rotate(45deg) none"),
              ParseErrorIs("Expected a function, found unexpected token"));
  EXPECT_THAT(parseAsCss("none()"), ParseErrorIs("Unexpected function 'none'"));
}

TEST(TransformParserCss, ParseErrors) {
  EXPECT_THAT(parseAsCss("("), ParseErrorIs("Expected a function, found unexpected token"));
  EXPECT_THAT(parseAsCss(")"), ParseErrorIs("Expected a function, found unexpected token"));
  EXPECT_THAT(parseAsCss("invalid("), ParseErrorIs("Unexpected function 'invalid'"));
  EXPECT_THAT(parseAsCss("invalid2()"), ParseErrorIs("Unexpected function 'invalid2'"));
  EXPECT_THAT(parseAsCss("scale(1),,scale(1)"),
              ParseErrorIs("Expected a function, found unexpected token"));
  EXPECT_THAT(parseAsCss(",scale(1)"), ParseErrorIs("Expected a function, found unexpected token"));
  EXPECT_THAT(parseAsCss("()"), ParseErrorIs("Expected a function, found unexpected token"));
  EXPECT_THAT(parseAsCss("scale(1))"), ParseErrorIs("Expected a function, found unexpected token"));
}

TEST(TransformParserCss, Matrix) {
  EXPECT_THAT(parseAsCss("matrix(1, 2, 3, 4, 5, 6)"), ParseResultIs(TransformIs(1, 2, 3, 4, 5, 6)));

  EXPECT_THAT(parseAsCss("matrix(1, 2, 3, 4, 5, 6"), ParseResultIs(TransformIs(1, 2, 3, 4, 5, 6)))
      << "Function without ')' is permitted";

  EXPECT_THAT(parseAsCss("  matrix( 1 , 2 , 3,4, 5 ,6 ) "),
              ParseResultIs(TransformIs(1, 2, 3, 4, 5, 6)));

  EXPECT_THAT(parseAsCss("matrix(-1,-2,-3,-4,-5,-6)"),
              ParseResultIs(TransformIs(-1, -2, -3, -4, -5, -6)));
}

TEST(TransformParserCss, MatrixCaseInsensitive) {
  EXPECT_THAT(parseAsCss("mAtRiX(1, 2, 3, 4, 5, 6)"), ParseResultIs(TransformIs(1, 2, 3, 4, 5, 6)))
      << "Function name is case-insensitive";
  EXPECT_THAT(parseAsCss("Matrix(1, 2, 3, 4, 5, 6)"), ParseResultIs(TransformIs(1, 2, 3, 4, 5, 6)))
      << "Function name is case-insensitive";
}

TEST(TransformParserCss, MatrixParseErrors) {
  // No parameters.
  EXPECT_THAT(parseAsCss("matrix()"), ParseErrorIs("Not enough parameters"));

  // Missing comma.
  EXPECT_THAT(parseAsCss("matrix(6,5,4 3,2,1)"), ParseErrorIs("Expected a comma"));

  // Invalid spacing.
  EXPECT_THAT(parseAsCss(" matrix ( \t 7 8 9 \r\n 10 11 12 ) "),
              ParseErrorIs("Expected a function, found unexpected token"))
      << "Spaces between ident and ( are not allowed in CSS mode";

  // Too few parameters.
  EXPECT_THAT(parseAsCss("matrix(1, 2, 3)"), ParseErrorIs("Not enough parameters"));
  EXPECT_THAT(parseAsCss("matrix(1, 2, 3, 4, 5)"), ParseErrorIs("Not enough parameters"));

  // Too many parameters.
  EXPECT_THAT(parseAsCss("matrix(1, 2, 3, 4, 5, 6, 7)"),
              ParseErrorIs("Unexpected parameters when parsing 'matrix'"));

  // Missing parens.
  EXPECT_THAT(parseAsCss("matrix"), ParseErrorIs("Expected a function, found unexpected token"));
  EXPECT_THAT(parseAsCss("matrix 1 2"),
              ParseErrorIs("Expected a function, found unexpected token"));
  EXPECT_THAT(parseAsCss("matrix("), ParseErrorIs("Not enough parameters"));
}

TEST(TransformParserCss, Translate) {
  EXPECT_THAT(parseAsCss("translate(2px)"), ParseResultIs(TransformIs(1, 0, 0, 1, 2, 0)));

  EXPECT_THAT(parseAsCss("translate(-2px"), ParseResultIs(TransformIs(1, 0, 0, 1, -2, 0)))
      << "Function without ')' is permitted";

  EXPECT_THAT(parseAsCss("translate(2px, 3px)"), ParseResultIs(TransformIs(1, 0, 0, 1, 2, 3)));

  EXPECT_THAT(parseAsCss(" translate( \t 5px \r,\n 3px ) "),
              ParseResultIs(TransformIs(1, 0, 0, 1, 5, 3)));

  EXPECT_THAT(parseAsCss("translate(-1px,-2px)"), ParseResultIs(TransformIs(1, 0, 0, 1, -1, -2)));
}

TEST(TransformParserCss, TranslateCaseInsensitive) {
  EXPECT_THAT(parseAsCss("tRaNsLaTe(2px)"), ParseResultIs(TransformIs(1, 0, 0, 1, 2, 0)))
      << "Function name is case-insensitive";
  EXPECT_THAT(parseAsCss("Translate(2px)"), ParseResultIs(TransformIs(1, 0, 0, 1, 2, 0)))
      << "Function name is case-insensitive";
}

TEST(TransformParserCss, TranslateUnits) {
  EXPECT_THAT(parseAsCss("translate(2em)"), ParseResultIs(TransformIs(1, 0, 0, 1, 32, 0)));

  EXPECT_THAT(parseAsCss("translate(50%, 75%)"), ParseResultIs(TransformIs(1, 0, 0, 1, 400, 450)));

  EXPECT_THAT(parseAsCss(" translate(72pt, 100px) "),
              ParseResultIs(TransformIs(1, 0, 0, 1, 96, 100)));
}

TEST(TransformParserCss, TranslateParseErrors) {
  // No parameters.
  EXPECT_THAT(parseAsCss("translate()"), ParseErrorIs("Not enough parameters"));

  // Invalid <length-percentage>.
  EXPECT_THAT(parseAsCss("translate(2)"), ParseErrorIs("Invalid length or percentage"));

  // Bad parameter count.
  EXPECT_THAT(parseAsCss("translate(2px,)"), ParseErrorIs("Not enough parameters"));

  // Missing comma.
  EXPECT_THAT(parseAsCss("translate(2px 4px)"), ParseErrorIs("Expected a comma"));

  // Invalid spacing.
  EXPECT_THAT(parseAsCss(" translate ( \t 3px ) "),
              ParseErrorIs("Expected a function, found unexpected token"));

  // Too many parameters.
  EXPECT_THAT(parseAsCss("translate(1px, 2px, 3px)"),
              ParseErrorIs("Unexpected parameters when parsing 'translate'"));
  EXPECT_THAT(parseAsCss("translate(1px, 2px,)"),
              ParseErrorIs("Unexpected parameters when parsing 'translate'"));

  // Missing parens.
  EXPECT_THAT(parseAsCss("translate"), ParseErrorIs("Expected a function, found unexpected token"));
  EXPECT_THAT(parseAsCss("translate 1px 2px"),
              ParseErrorIs("Expected a function, found unexpected token"));
  EXPECT_THAT(parseAsCss("translate("), ParseErrorIs("Not enough parameters"));
}

TEST(TransformParserCss, TranslateX) {
  EXPECT_THAT(parseAsCss("translateX(2px)"), ParseResultIs(TransformIs(1, 0, 0, 1, 2, 0)));

  EXPECT_THAT(parseAsCss("translateX( \t -3px ) "), ParseResultIs(TransformIs(1, 0, 0, 1, -3, 0)));

  EXPECT_THAT(parseAsCss("translateX(4px"), ParseResultIs(TransformIs(1, 0, 0, 1, 4, 0)))
      << "Function without ')' is permitted";
}

TEST(TransformParserCss, TranslateXCaseInsensitive) {
  EXPECT_THAT(parseAsCss("tRaNsLaTeX(2px)"), ParseResultIs(TransformIs(1, 0, 0, 1, 2, 0)))
      << "Function name is case-insensitive";
  EXPECT_THAT(parseAsCss("TranslateX(2px)"), ParseResultIs(TransformIs(1, 0, 0, 1, 2, 0)))
      << "Function name is case-insensitive";
}

TEST(TransformParserCss, TranslateXParseErrors) {
  // No parameters.
  EXPECT_THAT(parseAsCss("translateX()"), ParseErrorIs("Not enough parameters"));

  // Invalid <length-percentage>.
  EXPECT_THAT(parseAsCss("translateX(2)"), ParseErrorIs("Invalid length or percentage"));

  // Bad parameter count.
  EXPECT_THAT(parseAsCss("translateX(2px,)"), ParseErrorIs("Expected only one parameter"));

  // Invalid spacing.
  EXPECT_THAT(parseAsCss(" translateX ( \t 3px ) "),
              ParseErrorIs("Expected a function, found unexpected token"));

  // Too many parameters.
  EXPECT_THAT(parseAsCss("translateX(1px, 2px)"), ParseErrorIs("Expected only one parameter"));
  EXPECT_THAT(parseAsCss("translateX(1px, )"), ParseErrorIs("Expected only one parameter"));

  // Missing parens.
  EXPECT_THAT(parseAsCss("translateX"),
              ParseErrorIs("Expected a function, found unexpected token"));
  EXPECT_THAT(parseAsCss("translateX 1px"),
              ParseErrorIs("Expected a function, found unexpected token"));
  EXPECT_THAT(parseAsCss("translateX("), ParseErrorIs("Not enough parameters"));
}

TEST(TransformParserCss, TranslateY) {
  EXPECT_THAT(parseAsCss("translateY(2px)"), ParseResultIs(TransformIs(1, 0, 0, 1, 0, 2)));

  EXPECT_THAT(parseAsCss("translateY( \t -3px ) "), ParseResultIs(TransformIs(1, 0, 0, 1, 0, -3)));

  EXPECT_THAT(parseAsCss("translateY(4px"), ParseResultIs(TransformIs(1, 0, 0, 1, 0, 4)))
      << "Function without ')' is permitted";
}

TEST(TransformParserCss, TranslateYCaseInsensitive) {
  EXPECT_THAT(parseAsCss("tRaNsLaTeY(2px)"), ParseResultIs(TransformIs(1, 0, 0, 1, 0, 2)))
      << "Function name is case-insensitive";
  EXPECT_THAT(parseAsCss("TranslateY(2px)"), ParseResultIs(TransformIs(1, 0, 0, 1, 0, 2)))
      << "Function name is case-insensitive";
}

TEST(TransformParserCss, TranslateYParseErrors) {
  // No parameters.
  EXPECT_THAT(parseAsCss("translateY()"), ParseErrorIs("Not enough parameters"));

  // Invalid <length-percentage>.
  EXPECT_THAT(parseAsCss("translateY(2)"), ParseErrorIs("Invalid length or percentage"));

  // Bad parameter count.
  EXPECT_THAT(parseAsCss("translateY(2px,)"), ParseErrorIs("Expected only one parameter"));

  // Invalid spacing.
  EXPECT_THAT(parseAsCss(" translateY ( \t 3px ) "),
              ParseErrorIs("Expected a function, found unexpected token"));

  // Too many parameters.
  EXPECT_THAT(parseAsCss("translateY(1px, 2px)"), ParseErrorIs("Expected only one parameter"));
  EXPECT_THAT(parseAsCss("translateY(1px, )"), ParseErrorIs("Expected only one parameter"));

  // Missing parens.
  EXPECT_THAT(parseAsCss("translateY"),
              ParseErrorIs("Expected a function, found unexpected token"));
  EXPECT_THAT(parseAsCss("translateY 1px"),
              ParseErrorIs("Expected a function, found unexpected token"));
  EXPECT_THAT(parseAsCss("translateY("), ParseErrorIs("Not enough parameters"));
}

TEST(TransformParserCss, Scale) {
  EXPECT_THAT(parseAsCss("scale(2)"), ParseResultIs(TransformIs(2, 0, 0, 2, 0, 0)));

  EXPECT_THAT(parseAsCss("scale(4"), ParseResultIs(TransformIs(4, 0, 0, 4, 0, 0)))
      << "Function without ')' is permitted";

  EXPECT_THAT(parseAsCss("scale(-2, 3)"), ParseResultIs(TransformIs(-2, 0, 0, 3, 0, 0)));

  EXPECT_THAT(parseAsCss("scale( \t -3 ) "), ParseResultIs(TransformIs(-3, 0, 0, -3, 0, 0)));

  EXPECT_THAT(parseAsCss("scale( \t 5 \r,\n 3 ) "), ParseResultIs(TransformIs(5, 0, 0, 3, 0, 0)));

  EXPECT_THAT(parseAsCss("scale(-1,-2)"), ParseResultIs(TransformIs(-1, 0, 0, -2, 0, 0)));
}

TEST(TransformParserCss, ScaleCaseInsensitive) {
  EXPECT_THAT(parseAsCss("sCaLe(2)"), ParseResultIs(TransformIs(2, 0, 0, 2, 0, 0)))
      << "Function name is case-insensitive";
  EXPECT_THAT(parseAsCss("Scale(2)"), ParseResultIs(TransformIs(2, 0, 0, 2, 0, 0)))
      << "Function name is case-insensitive";
}

TEST(TransformParserCss, ScaleParseErrors) {
  // No parameters.
  EXPECT_THAT(parseAsCss("scale()"), ParseErrorIs("Not enough parameters"));
  EXPECT_THAT(parseAsCss("scale(,)"), ParseErrorIs("Expected a number"));

  // Invalid spacing.
  EXPECT_THAT(parseAsCss("scale (-3)"), ParseErrorIs("Expected a function, found unexpected token"))
      << "Spaces between ident and ( are not allowed in CSS mode";

  // Missing a comma.
  EXPECT_THAT(parseAsCss("scale(-2 3)"), ParseErrorIs("Expected a comma"));

  // Too many commas.
  EXPECT_THAT(parseAsCss("scale(-2,,3)"), ParseErrorIs("Expected a number"));

  // Bad parameter count.
  EXPECT_THAT(parseAsCss("scale(1,)"), ParseErrorIs("Not enough parameters"));

  // Too many parameters.
  EXPECT_THAT(parseAsCss("scale(1, 2, 3)"),
              ParseErrorIs("Unexpected parameters when parsing 'scale'"));
  EXPECT_THAT(parseAsCss("scale(1, 2,)"),
              ParseErrorIs("Unexpected parameters when parsing 'scale'"));

  // Missing parens.
  EXPECT_THAT(parseAsCss("scale"), ParseErrorIs("Expected a function, found unexpected token"));
  EXPECT_THAT(parseAsCss("scale 1 2"), ParseErrorIs("Expected a function, found unexpected token"));
  EXPECT_THAT(parseAsCss("scale("), ParseErrorIs("Not enough parameters"));
}

TEST(TransformParserCss, ScaleX) {
  EXPECT_THAT(parseAsCss("scaleX(2)"), ParseResultIs(TransformIs(2, 0, 0, 1, 0, 0)));
  EXPECT_THAT(parseAsCss("scaleX( \t -3 ) "), ParseResultIs(TransformIs(-3, 0, 0, 1, 0, 0)));

  EXPECT_THAT(parseAsCss("scaleX(4"), ParseResultIs(TransformIs(4, 0, 0, 1, 0, 0)))
      << "Function without ')' is permitted";
}

TEST(TransformParserCss, ScaleXCaseInsensitive) {
  EXPECT_THAT(parseAsCss("sCaLeX(2)"), ParseResultIs(TransformIs(2, 0, 0, 1, 0, 0)))
      << "Function name is case-insensitive";
  EXPECT_THAT(parseAsCss("ScaleX(2)"), ParseResultIs(TransformIs(2, 0, 0, 1, 0, 0)))
      << "Function name is case-insensitive";
}

TEST(TransformParserCss, ScaleXParseErrors) {
  // No parameters.
  EXPECT_THAT(parseAsCss("scaleX()"), ParseErrorIs("Not enough parameters"));
  EXPECT_THAT(parseAsCss("scaleX(,)"), ParseErrorIs("Expected a number"));

  // Invalid spacing.
  EXPECT_THAT(parseAsCss("scaleX (-3)"),
              ParseErrorIs("Expected a function, found unexpected token"))
      << "Spaces between ident and ( are not allowed in CSS mode";

  // Bad parameter count.
  EXPECT_THAT(parseAsCss("scaleX(1,)"), ParseErrorIs("Expected only one parameter"));

  // Too many parameters.
  EXPECT_THAT(parseAsCss("scaleX(1, 2)"), ParseErrorIs("Expected only one parameter"));

  // Missing parens.
  EXPECT_THAT(parseAsCss("scaleX"), ParseErrorIs("Expected a function, found unexpected token"));
  EXPECT_THAT(parseAsCss("scaleX 1"), ParseErrorIs("Expected a function, found unexpected token"));
  EXPECT_THAT(parseAsCss("scaleX("), ParseErrorIs("Not enough parameters"));
}

TEST(TransformParserCss, ScaleY) {
  EXPECT_THAT(parseAsCss("scaleY(2)"), ParseResultIs(TransformIs(1, 0, 0, 2, 0, 0)));
  EXPECT_THAT(parseAsCss("scaleY( \t -3 ) "), ParseResultIs(TransformIs(1, 0, 0, -3, 0, 0)));

  EXPECT_THAT(parseAsCss("scaleY(4"), ParseResultIs(TransformIs(1, 0, 0, 4, 0, 0)))
      << "Function without ')' is permitted";
}

TEST(TransformParserCss, ScaleYCaseInsensitive) {
  EXPECT_THAT(parseAsCss("sCaLeY(2)"), ParseResultIs(TransformIs(1, 0, 0, 2, 0, 0)))
      << "Function name is case-insensitive";
  EXPECT_THAT(parseAsCss("ScaleY(2)"), ParseResultIs(TransformIs(1, 0, 0, 2, 0, 0)))
      << "Function name is case-insensitive";
}

TEST(TransformParserCss, ScaleYParseErrors) {
  // No parameters.
  EXPECT_THAT(parseAsCss("scaleY()"), ParseErrorIs("Not enough parameters"));
  EXPECT_THAT(parseAsCss("scaleY(,)"), ParseErrorIs("Expected a number"));

  // Invalid spacing.
  EXPECT_THAT(parseAsCss("scaleY (-3)"),
              ParseErrorIs("Expected a function, found unexpected token"))
      << "Spaces between ident and ( are not allowed in CSS mode";

  // Bad parameter count.
  EXPECT_THAT(parseAsCss("scaleY(1,)"), ParseErrorIs("Expected only one parameter"));

  // Too many parameters.
  EXPECT_THAT(parseAsCss("scaleY(1, 2)"), ParseErrorIs("Expected only one parameter"));

  // Missing parens.
  EXPECT_THAT(parseAsCss("scaleY"), ParseErrorIs("Expected a function, found unexpected token"));
  EXPECT_THAT(parseAsCss("scaleY 1"), ParseErrorIs("Expected a function, found unexpected token"));
  EXPECT_THAT(parseAsCss("scaleY("), ParseErrorIs("Not enough parameters"));
}

TEST(TransformParserCss, Rotate) {
  EXPECT_THAT(parseAsCss("rotate(0)"), ParseResultIs(TransformIsIdentity()));
  EXPECT_THAT(parseAsCss("rotate(45deg)"),
              ParseResultIs(TransformIs(kInvSqrt2, kInvSqrt2, -kInvSqrt2, kInvSqrt2, 0, 0)));
  // This is near-identity, but not close enough for isIdentity() to return true.
  EXPECT_THAT(parseAsCss("rotate(360deg)"), ParseResultIs(TransformIs(1, 0, 0, 1, 0, 0)));
  EXPECT_THAT(parseAsCss("rotate(90deg)"), ParseResultIs(TransformIs(0, 1, -1, 0, 0, 0)));
  EXPECT_THAT(parseAsCss("rotate(180deg)"), ParseResultIs(TransformIs(-1, 0, 0, -1, 0, 0)));

  EXPECT_THAT(parseAsCss("rotate( \t -90deg ) "), ParseResultIs(TransformIs(0, -1, 1, 0, 0, 0)));
}

TEST(TransformParserCss, RotateCaseInsensitive) {
  EXPECT_THAT(parseAsCss("rOtAtE(45deg)"),
              ParseResultIs(TransformIs(kInvSqrt2, kInvSqrt2, -kInvSqrt2, kInvSqrt2, 0, 0)))
      << "Function name is case-insensitive";
  EXPECT_THAT(parseAsCss("Rotate(45deg)"),
              ParseResultIs(TransformIs(kInvSqrt2, kInvSqrt2, -kInvSqrt2, kInvSqrt2, 0, 0)))
      << "Function name is case-insensitive";
}

TEST(TransformParserCss, RotateUnits) {
  EXPECT_THAT(parseAsCss("rotate(0.5turn)"), ParseResultIs(TransformIs(-1, 0, 0, -1, 0, 0)));
  EXPECT_THAT(parseAsCss("rotate(3.14159265359rad)"),
              ParseResultIs(TransformIs(-1, 0, 0, -1, 0, 0)));
  EXPECT_THAT(parseAsCss("rotate(200grad)"), ParseResultIs(TransformIs(-1, 0, 0, -1, 0, 0)));
}

TEST(TransformParserCss, RotateParseErrors) {
  // No parameters.
  EXPECT_THAT(parseAsCss("rotate()"), ParseErrorIs("Not enough parameters"));

  // Invalid spacing.
  EXPECT_THAT(parseAsCss("rotate ( \t -90deg ) "),
              ParseErrorIs("Expected a function, found unexpected token"))
      << "Spaces between ident and ( are not allowed in CSS mode";

  // Bad parameter count.
  EXPECT_THAT(parseAsCss("rotate(1deg,)"), ParseErrorIs("Expected only one parameter"));
  EXPECT_THAT(parseAsCss("rotate(1deg, 2deg)"), ParseErrorIs("Expected only one parameter"));
  EXPECT_THAT(parseAsCss("rotate(1deg, 2deg, )"), ParseErrorIs("Expected only one parameter"));
  EXPECT_THAT(parseAsCss("rotate(1deg, 2deg, 3deg, 4deg)"),
              ParseErrorIs("Expected only one parameter"));

  // Missing parens.
  EXPECT_THAT(parseAsCss("rotate"), ParseErrorIs("Expected a function, found unexpected token"));
  EXPECT_THAT(parseAsCss("rotate 1deg, 2deg"),
              ParseErrorIs("Expected a function, found unexpected token"));
  EXPECT_THAT(parseAsCss("rotate("), ParseErrorIs("Not enough parameters"));
}

TEST(TransformParserCss, Skew) {
  EXPECT_THAT(parseAsCss("skew(2deg)"), ParseResultIs(TransformIs(1, 0, 0.0349208, 1, 0, 0)));

  EXPECT_THAT(parseAsCss("skew(4deg"), ParseResultIs(TransformIs(1, 0, 0.0699268, 1, 0, 0)))
      << "Function without ')' is permitted";

  EXPECT_THAT(parseAsCss("skew(-2deg, 3deg)"),
              ParseResultIs(TransformIs(1, 0.0524078, -0.0349208, 1, 0, 0)));

  EXPECT_THAT(parseAsCss("skew( \t -3deg ) "),
              ParseResultIs(TransformIs(1, 0, -0.0524078, 1, 0, 0)));

  EXPECT_THAT(parseAsCss("skew( \t 5deg \r,\n 3deg ) "),
              ParseResultIs(TransformIs(1, 0.0524078, 0.0874887, 1, 0, 0)));

  EXPECT_THAT(parseAsCss("skew(-1deg,-2deg)"),
              ParseResultIs(TransformIs(1, -0.0349208, -0.0174551, 1, 0, 0)));
}

TEST(TransformParserCss, SkewCaseInsensitive) {
  EXPECT_THAT(parseAsCss("sKeW(45deg)"), ParseResultIs(TransformIs(1, 0, 1, 1, 0, 0)))
      << "Function name is case-insensitive";
  EXPECT_THAT(parseAsCss("Skew(45deg)"), ParseResultIs(TransformIs(1, 0, 1, 1, 0, 0)))
      << "Function name is case-insensitive";
}

TEST(TransformParserCss, SkewParseErrors) {
  // No parameters.
  EXPECT_THAT(parseAsCss("skew()"), ParseErrorIs("Not enough parameters"));
  EXPECT_THAT(parseAsCss("skew(,)"), ParseErrorIs("Invalid angle"));

  // Invalid spacing.
  EXPECT_THAT(parseAsCss("skew (-3deg)"),
              ParseErrorIs("Expected a function, found unexpected token"))
      << "Spaces between ident and ( are not allowed in CSS mode";

  // Missing a comma.
  EXPECT_THAT(parseAsCss("skew(-2deg 3deg)"), ParseErrorIs("Expected a comma"));

  // Too many commas.
  EXPECT_THAT(parseAsCss("skew(-2deg,,3deg)"), ParseErrorIs("Invalid angle"));

  // Bad parameter count.
  EXPECT_THAT(parseAsCss("skew(1deg,)"), ParseErrorIs("Not enough parameters"));

  // Too many parameters.
  EXPECT_THAT(parseAsCss("skew(1deg, 2deg, 3deg)"),
              ParseErrorIs("Unexpected parameters when parsing 'skew'"));
  EXPECT_THAT(parseAsCss("skew(1deg, 2deg,)"),
              ParseErrorIs("Unexpected parameters when parsing 'skew'"));

  // Missing parens.
  EXPECT_THAT(parseAsCss("skew"), ParseErrorIs("Expected a function, found unexpected token"));
  EXPECT_THAT(parseAsCss("skew 1deg 2deg"),
              ParseErrorIs("Expected a function, found unexpected token"));
  EXPECT_THAT(parseAsCss("skew("), ParseErrorIs("Not enough parameters"));
}

TEST(TransformParserCss, SkewX) {
  EXPECT_THAT(parseAsCss("skewX(0)"), ParseResultIs(TransformIsIdentity()));
  EXPECT_THAT(parseAsCss("skewX(0"), ParseResultIs(TransformIsIdentity()))
      << "Function without ')' is permitted";

  {
    auto maybeTransform = parseAsCss("skewX(45deg)");
    EXPECT_THAT(maybeTransform, ParseResultIs(TransformIs(1, 0, 1, 1, 0, 0)));

    const Transform2d t = maybeTransform.result();
    EXPECT_THAT(t.transformVector({0, 0}), Vector2Near(0, 0));
    EXPECT_THAT(t.transformVector({50, 50}), Vector2Near(100, 50));
    EXPECT_THAT(t.transformVector({50, 100}), Vector2Near(150, 100));

    EXPECT_THAT(t.transformPosition({0, 0}), Vector2Near(0, 0));
    EXPECT_THAT(t.transformPosition({50, 50}), Vector2Near(100, 50));
    EXPECT_THAT(t.transformPosition({50, 100}), Vector2Near(150, 100));
  }

  {
    auto maybeTransform = parseAsCss("skewX( \t -45deg ) ");
    EXPECT_THAT(maybeTransform, ParseResultIs(TransformIs(1, 0, -1, 1, 0, 0)));

    const Transform2d t = maybeTransform.result();
    EXPECT_THAT(t.transformVector({0, 0}), Vector2Near(0, 0));
    EXPECT_THAT(t.transformVector({50, 50}), Vector2Near(0, 50));
    EXPECT_THAT(t.transformVector({50, 100}), Vector2Near(-50, 100));

    EXPECT_THAT(t.transformPosition({0, 0}), Vector2Near(0, 0));
    EXPECT_THAT(t.transformPosition({50, 50}), Vector2Near(0, 50));
    EXPECT_THAT(t.transformPosition({50, 100}), Vector2Near(-50, 100));
  }
}

TEST(TransformParserCss, SkewXCaseInsensitive) {
  EXPECT_THAT(parseAsCss("sKeWx(45deg)"), ParseResultIs(TransformIs(1, 0, 1, 1, 0, 0)))
      << "Function name is case-insensitive";
  EXPECT_THAT(parseAsCss("SkewX(45deg)"), ParseResultIs(TransformIs(1, 0, 1, 1, 0, 0)))
      << "Function name is case-insensitive";
}

TEST(TransformParserCss, SkewXParseErrors) {
  // No parameters.
  EXPECT_THAT(parseAsCss("skewX()"), ParseErrorIs("Not enough parameters"));

  // Invalid spacing.
  EXPECT_THAT(parseAsCss("skewX ( \t -45deg ) "),
              ParseErrorIs("Expected a function, found unexpected token"))
      << "Spaces between ident and ( are not allowed in CSS mode";

  // Bad parameter count.
  EXPECT_THAT(parseAsCss("skewX(1deg,)"), ParseErrorIs("Expected only one parameter"));
  EXPECT_THAT(parseAsCss("skewX(1deg, 2deg)"), ParseErrorIs("Expected only one parameter"));

  // Missing parens.
  EXPECT_THAT(parseAsCss("skewX"), ParseErrorIs("Expected a function, found unexpected token"));
  EXPECT_THAT(parseAsCss("skewX 1deg 2deg"),
              ParseErrorIs("Expected a function, found unexpected token"));
  EXPECT_THAT(parseAsCss("skewX("), ParseErrorIs("Not enough parameters"));
}

TEST(TransformParserCss, SkewY) {
  EXPECT_THAT(parseAsCss("skewY(0)"), ParseResultIs(TransformIsIdentity()));
  EXPECT_THAT(parseAsCss("skewY(0"), ParseResultIs(TransformIsIdentity()))
      << "Function without ')' is permitted";

  {
    auto maybeTransform = parseAsCss("skewY(45deg)");
    EXPECT_THAT(maybeTransform, ParseResultIs(TransformIs(1, 1, 0, 1, 0, 0)));

    const Transform2d t = maybeTransform.result();
    EXPECT_THAT(t.transformVector({0, 0}), Vector2Near(0, 0));
    EXPECT_THAT(t.transformVector({50, 50}), Vector2Near(50, 100));
    EXPECT_THAT(t.transformVector({50, 100}), Vector2Near(50, 150));

    EXPECT_THAT(t.transformPosition({0, 0}), Vector2Near(0, 0));
    EXPECT_THAT(t.transformPosition({50, 50}), Vector2Near(50, 100));
    EXPECT_THAT(t.transformPosition({50, 100}), Vector2Near(50, 150));
  }

  {
    auto maybeTransform = parseAsCss("skewY( \t -45deg ) ");
    EXPECT_THAT(maybeTransform, ParseResultIs(TransformIs(1, -1, 0, 1, 0, 0)));

    const Transform2d t = maybeTransform.result();
    EXPECT_THAT(t.transformVector({0, 0}), Vector2Near(0, 0));
    EXPECT_THAT(t.transformVector({50, 50}), Vector2Near(50, 0));
    EXPECT_THAT(t.transformVector({100, 50}), Vector2Near(100, -50));

    EXPECT_THAT(t.transformPosition({0, 0}), Vector2Near(0, 0));
    EXPECT_THAT(t.transformPosition({50, 50}), Vector2Near(50, 0));
    EXPECT_THAT(t.transformPosition({100, 50}), Vector2Near(100, -50));
  }
}

TEST(TransformParserCss, SkewYCaseInsensitive) {
  EXPECT_THAT(parseAsCss("sKeWy(45deg)"), ParseResultIs(TransformIs(1, 1, 0, 1, 0, 0)))
      << "Function name is case-insensitive";
  EXPECT_THAT(parseAsCss("SkewY(45deg)"), ParseResultIs(TransformIs(1, 1, 0, 1, 0, 0)))
      << "Function name is case-insensitive";
}

TEST(TransformParserCss, SkewYParseErrors) {
  // No parameters.
  EXPECT_THAT(parseAsCss("skewY()"), ParseErrorIs("Not enough parameters"));

  // Invalid spacing.
  EXPECT_THAT(parseAsCss("skewY ( \t -45deg ) "),
              ParseErrorIs("Expected a function, found unexpected token"))
      << "Spaces between ident and ( are not allowed in CSS mode";

  // Bad parameter count.
  EXPECT_THAT(parseAsCss("skewY(1deg,)"), ParseErrorIs("Expected only one parameter"));
  EXPECT_THAT(parseAsCss("skewY(1deg, 2deg)"), ParseErrorIs("Expected only one parameter"));

  // Missing parens.
  EXPECT_THAT(parseAsCss("skewY"), ParseErrorIs("Expected a function, found unexpected token"));
  EXPECT_THAT(parseAsCss("skewY 1deg 2deg"),
              ParseErrorIs("Expected a function, found unexpected token"));
  EXPECT_THAT(parseAsCss("skewY("), ParseErrorIs("Not enough parameters"));
}

TEST(TransformParserCss, MultiplicationOrder) {
  {
    const Transform2d t = Transform2d::Translate({-50, 100}) * Transform2d::Scale({2, 2}) *
                          Transform2d::Rotate(MathConstants<double>::kHalfPi * 0.5);

    EXPECT_THAT(parseAsCss("rotate(45deg) scale(2) translate(-50px, 100px)"),
                ParseResultIs(TransformEq(t)));
  }

  {
    const Transform2d t = Transform2d::Rotate(MathConstants<double>::kHalfPi * 0.5) *
                          Transform2d::Scale({1.5, 1.5}) * Transform2d::Translate({80, 80});

    EXPECT_THAT(parseAsCss("translate(80px, 80px) scale(1.5, 1.5) \n rotate(45deg) "),
                ParseResultIs(TransformEq(t)));
  }
}

TEST(TransformParserCss, CompositeCaseSensitivity) {
  EXPECT_THAT(
      parseAsCss("ScAlE(2) TrAnSlAtE(2px) RoTaTe(45deg)"),
      ParseResultIs(TransformIs(2 * kInvSqrt2, 2 * kInvSqrt2, -2 * kInvSqrt2, 2 * kInvSqrt2, 4, 0)))
      << "Function names are case-insensitive";
  EXPECT_THAT(parseAsCss("sKeW(45deg) sKeWx(45deg) sKeWy(45deg)"),
              ParseResultIs(TransformIs(3, 1, 2, 1, 0, 0)))
      << "Function names are case-insensitive";
}

TEST(TransformParserCss, AdjacentFunctionsComposeLeftToRight) {
  // Per CSS Transforms 1 section 7, a transform function list is the left-to-right matrix product.
  // For `rotate(90deg) scale(2, 1)`, scale is applied to the point first, then rotate:
  // (1, 0) -> (2, 0) -> (0, 2).
  {
    auto cssResult = parseAsCss("rotate(90deg) scale(2, 1)");
    ASSERT_THAT(cssResult, ParseResultIs(TransformIs(0, 2, -1, 0, 0, 0)));
    EXPECT_THAT(cssResult.result().transformPosition({1, 0}), Vector2Near(0, 2));

    auto svgResult = TransformParser::Parse("rotate(90) scale(2, 1)");
    ASSERT_THAT(svgResult, NoParseError());
    EXPECT_THAT(cssResult.result(), TransformEq(svgResult.result()));
  }

  // Reversing the order gives the opposite product: (1, 0) -> (0, 1) -> (0, 1).
  {
    auto cssResult = parseAsCss("scale(2, 1) rotate(90deg)");
    ASSERT_THAT(cssResult, ParseResultIs(TransformIs(0, 1, -2, 0, 0, 0)));
    EXPECT_THAT(cssResult.result().transformPosition({1, 0}), Vector2Near(0, 1));

    auto svgResult = TransformParser::Parse("scale(2, 1) rotate(90)");
    ASSERT_THAT(svgResult, NoParseError());
    EXPECT_THAT(cssResult.result(), TransformEq(svgResult.result()));
  }

  // Adjacent matrix() + scale() and skewX() + skewY() must also match SVG transform attribute
  // order.
  for (const auto& [cssText, svgText] :
       std::array<std::pair<std::string_view, std::string_view>, 3>{{
           {"matrix(1, 0, 0, 1, 10, 20) scale(2, 3)", "matrix(1, 0, 0, 1, 10, 20) scale(2, 3)"},
           {"scale(2, 3) matrix(1, 0, 0, 1, 10, 20)", "scale(2, 3) matrix(1, 0, 0, 1, 10, 20)"},
           {"skewX(45deg) skewY(45deg)", "skewX(45) skewY(45)"},
       }}) {
    SCOPED_TRACE(cssText);
    auto cssResult = parseAsCss(cssText);
    auto svgResult = TransformParser::Parse(svgText);
    ASSERT_THAT(cssResult, NoParseError());
    ASSERT_THAT(svgResult, NoParseError());
    EXPECT_THAT(cssResult.result(), TransformEq(svgResult.result()));
  }
}

/**
 * Out-of-range CSS numeric literals clamp to finite `double` bounds per CSS Values 4, while
 * composing finite functions whose eager matrix product overflows is reported as an error rather
 * than producing a transform with infinite or NaN components.
 */
TEST(TransformParserCss, RejectsTransformsThatOverflow) {
  constexpr double kMax = std::numeric_limits<double>::max();
  constexpr double kMin = std::numeric_limits<double>::lowest();
  EXPECT_THAT(parseAsCss("scale(1e400)"), ParseResultIs(TransformIs(kMax, 0, 0, kMax, 0, 0)));
  EXPECT_THAT(parseAsCss("matrix(1e400, 0, 0, 1, 0, 0)"),
              ParseResultIs(TransformIs(kMax, 0, 0, 1, 0, 0)));
  EXPECT_THAT(parseAsCss("translate(1e400px)"), ParseResultIs(TransformIs(1, 0, 0, 1, kMax, 0)));
  EXPECT_THAT(parseAsCss("translateY(-1e400px)"), ParseResultIs(TransformIs(1, 0, 0, 1, 0, kMin)));
  EXPECT_THAT(parseAsCss("rotate(1e400deg)"), ParseResultIs(TransformIs(1, 0, 0, 1, 0, 0)));
  EXPECT_THAT(parseAsCss("rotate(1e308turn)"), ParseResultIs(TransformIs(1, 0, 0, 1, 0, 0)));

  EXPECT_THAT(parseAsCss("scale(1e200) scale(1e200)"), ParseErrorIs("Transform out of range"));
  EXPECT_THAT(parseAsCss("scale(1e200) scale(1e200) scale(0)"),
              ParseErrorIs("Transform out of range"));
  EXPECT_THAT(parseAsCss("scale(1e400) scale(2)"), ParseErrorIs("Transform out of range"));

  // Large values that stay finite still parse.
  EXPECT_THAT(parseAsCss("scale(1e200) scale(1e-200)"), NoParseError());
}

TEST(TransformParserCss, MathFunctionsAndDeferredScale) {
  // Constant math functions fold eagerly.
  EXPECT_THAT(parseAsCss("translate(calc(10px + 5px), max(4px, 8px))"),
              ParseResultIs(TransformIs(1, 0, 0, 1, 15, 8)));
  EXPECT_THAT(parseAsCss("scale(50%, calc(1 + 1))"),
              ParseResultIs(TransformIs(0.5, 0, 0, 2, 0, 0)));
  EXPECT_THAT(parseAsCss("rotate(calc(45deg * 2))"), ParseResultIs(TransformIs(0, 1, -1, 0, 0, 0)));

  // Deferred font-metric scale: scale(calc(1lh / 24px)) evaluates against FontMetrics.lhPx.
  const auto components =
      css::parser::ValueParser::Parse("translate(1lh, 0.5lh) scale(calc(1lh / 24px))");
  auto parsed = CssTransformParser::Parse(components);
  ASSERT_THAT(parsed, NoParseError());

  FontMetrics fm;
  fm.fontSize = 16.0;
  fm.lhPx = 20.0;
  const Transform2d resolved = parsed.result().compute(Box2d::FromXYWH(0, 0, 100, 100), fm);
  // Column-matrix product: T(20, 10) * S(20/24). Donner operator* is left-first: S * T.
  const double s = 20.0 / 24.0;
  EXPECT_THAT(resolved, TransformIs(s, 0, 0, s, 20.0, 10.0));
}

TEST(TransformParserCss, UsesViewBox) {
  const auto usesViewBox = [](std::string_view input) -> ParseResult<bool> {
    const std::vector<css::ComponentValue> components = css::parser::ValueParser::Parse(input);
    auto parsed = CssTransformParser::Parse(components);
    if (parsed.hasError()) {
      return std::move(parsed.error());
    }
    return parsed.result().usesViewBox();
  };
  for (const std::string_view input :
       {"none", "translate(1px, 2em) scale(2) rotate(45deg)", "scale(50%)",
        "scale(calc(1em / 2px))", "translate(calc(1px + 1em), 0)"}) {
    SCOPED_TRACE(input);
    EXPECT_THAT(usesViewBox(input), ParseResultIs(false));
  }
  for (const std::string_view input :
       {"translate(50%, 0)", "translate(0, 50%)", "translateX(calc(1px + 10%))",
        "scale(2) translate(10vw, 0)", "scale(calc(10vw / 1px))", "rotate(calc(1vh / 1px * 1deg))",
        "skewX(calc(1vh / 1px * 1deg))", "matrix(1, 0, 0, 1, calc(1vw / 1px), 0)"}) {
    SCOPED_TRACE(input);
    EXPECT_THAT(usesViewBox(input), ParseResultIs(true));
  }
}

TEST(TransformParserCss, ComputeClampsUnitOverflowsAndSuppressesComposedOverflows) {
  constexpr double kMax = std::numeric_limits<double>::max();
  constexpr double kMin = std::numeric_limits<double>::lowest();
  const Box2d referenceBox = Box2d::FromXYWH(0, 0, 100, 100);
  const FontMetrics defaultMetrics;

  const auto computeCssOnReferenceBox = [&](std::string_view input) -> ParseResult<Transform2d> {
    const std::vector<css::ComponentValue> components = css::parser::ValueParser::Parse(input);
    auto parsed = CssTransformParser::Parse(components);
    if (parsed.hasError()) {
      return std::move(parsed.error());
    }
    return parsed.result().compute(referenceBox, defaultMetrics);
  };

  // Resolved unit and percentage overflows clamp to +-DBL_MAX per CSS Values 4 numeric range rules,
  // without introducing inf or NaN through inf * 0 in matrix multiplication.
  EXPECT_THAT(computeCssOnReferenceBox("translate(1e400in)"),
              ParseResultIs(TransformEq(Transform2d::Translate(kMax, 0.0))));
  EXPECT_THAT(computeCssOnReferenceBox("translate(1e400in) scale(0)"),
              ParseResultIs(TransformIs(0, 0, 0, 0, kMax, 0)));
  EXPECT_THAT(computeCssOnReferenceBox("scale(0) translate(1e400in)"),
              ParseResultIs(TransformIs(0, 0, 0, 0, 0, 0)));
  EXPECT_THAT(computeCssOnReferenceBox("translate(1e400px) scale(2)"),
              ParseResultIs(TransformIs(2, 0, 0, 2, kMax, 0)));
  EXPECT_THAT(computeCssOnReferenceBox("translate(1e308in, 0)"),
              ParseResultIs(TransformEq(Transform2d::Translate(kMax, 0.0))));
  EXPECT_THAT(computeCssOnReferenceBox("translate(0, -1e308in)"),
              ParseResultIs(TransformEq(Transform2d::Translate(0.0, kMin))));
  EXPECT_THAT(computeCssOnReferenceBox("translate(1e307%, 0)"),
              ParseResultIs(TransformEq(Transform2d::Translate(kMax, 0.0))));
  EXPECT_THAT(computeCssOnReferenceBox("translate(1e308em)"),
              ParseResultIs(TransformEq(Transform2d::Translate(kMax, 0.0))));

  // Clamping 1e308in to DBL_MAX before composing keeps rotate(45deg) * translate(DBL_MAX, 0)
  // finite: e = DBL_MAX * cos(45deg) and f = DBL_MAX * sin(45deg).
  const Transform2d expectedRotatedTranslateFromLocal =
      Transform2d::Translate(kMax, 0.0) * Transform2d::Rotate(MathConstants<double>::kHalfPi * 0.5);
  EXPECT_THAT(computeCssOnReferenceBox("rotate(45deg) translate(1e308in)"),
              ParseResultIs(TransformEq(expectedRotatedTranslateFromLocal)));

  // When matrix multiplication of individually finite steps still overflows, compute() returns a
  // finite non-invertible zero-scale matrix per CSS Transforms 1 rather than non-finite entries.
  EXPECT_THAT(computeCssOnReferenceBox("rotate(45deg) translate(1e308in, -1e308in)"),
              ParseResultIs(TransformEq(Transform2d::Scale(0.0, 0.0))));
  EXPECT_THAT(computeCssOnReferenceBox("scale(1e200) translateX(1e200px)"),
              ParseResultIs(TransformEq(Transform2d::Scale(0.0, 0.0))));
  EXPECT_THAT(computeCssOnReferenceBox("scale(1e200) translate(1em) scale(1e200)"),
              ParseResultIs(TransformEq(Transform2d::Scale(0.0, 0.0))));
  EXPECT_THAT(computeCssOnReferenceBox("scale(1e200) scale(1e200)"),
              ParseErrorIs("Transform out of range"));

  // Deferred CSS math expressions in scale(), rotate(), skew(), and matrix() clamp infinities to
  // +-DBL_MAX, clamp out-of-range periodic angles to 0deg, and censor NaN to 0 per CSS Values 4.
  EXPECT_THAT(computeCssOnReferenceBox("scale(calc(1e308 * 1em / 1px), calc(-1e308 * 1em / 1px))"),
              ParseResultIs(TransformEq(Transform2d::Scale(kMax, kMin))));
  EXPECT_THAT(computeCssOnReferenceBox("scale(calc(0em / 0em), 2)"),
              ParseResultIs(TransformEq(Transform2d::Scale(0.0, 2.0))));
  EXPECT_THAT(computeCssOnReferenceBox("rotate(calc(0em / 0em * 1deg))"),
              ParseResultIs(TransformEq(Transform2d())));
  EXPECT_THAT(computeCssOnReferenceBox("rotate(calc(1e308deg * 10 + 0deg * sign(1em)))"),
              ParseResultIs(TransformEq(Transform2d())));
  EXPECT_THAT(
      computeCssOnReferenceBox("skew(calc(1e308 * 1em / 1px * 1deg), calc(0em / 0em * 1deg))"),
      ParseResultIs(TransformEq(Transform2d())));
  EXPECT_THAT(
      computeCssOnReferenceBox("matrix(1, 0, 0, 1, calc(1e308 * 1em / 1px), calc(0em / 0em))"),
      ParseResultIs(TransformEq(Transform2d::Translate(kMax, 0.0))));

  // Direct deferred ComputeStep overloads must clamp non-finite scalar evaluations rather than
  // substituting an identity transform.
  const double inf = std::numeric_limits<double>::infinity();
  const double nan = std::numeric_limits<double>::quiet_NaN();
  CssMathExpr::Instruction pushTwoEm;
  pushTwoEm.op = CssMathOp::PushRelativeLength;
  pushTwoEm.unit = LengthUnit::Em;
  pushTwoEm.literal = 2.0;
  CssMathExpr::Instruction pushSixteen;
  pushSixteen.op = CssMathOp::PushNumber;
  pushSixteen.literal = 16.0;
  CssMathExpr::Instruction divOp;
  divOp.op = CssMathOp::Div;
  const CssMathScalar deferredTwo =
      CssMathScalar::FromExpr(CssMathExpr::Create({pushTwoEm, pushSixteen, divOp}));

  CssTransform deferredScale;
  deferredScale.appendScale(deferredTwo, CssMathScalar(inf));
  EXPECT_THAT(deferredScale.compute(referenceBox, defaultMetrics),
              TransformEq(Transform2d::Scale(2.0, kMax)));

  CssTransform deferredScaleNan;
  deferredScaleNan.appendScale(CssMathScalar(nan), deferredTwo);
  EXPECT_THAT(deferredScaleNan.compute(referenceBox, defaultMetrics),
              TransformEq(Transform2d::Scale(0.0, 2.0)));

  CssMathExpr::Instruction pushQuarterPiEm;
  pushQuarterPiEm.op = CssMathOp::PushRelativeLength;
  pushQuarterPiEm.unit = LengthUnit::Em;
  pushQuarterPiEm.literal = MathConstants<double>::kHalfPi * 0.5;
  const CssMathScalar deferredQuarterPi =
      CssMathScalar::FromExpr(CssMathExpr::Create({pushQuarterPiEm, pushSixteen, divOp}));

  CssTransform deferredSkew;
  deferredSkew.appendSkew(deferredQuarterPi, CssMathScalar(inf));
  EXPECT_THAT(deferredSkew.compute(referenceBox, defaultMetrics),
              TransformIs(1.0, 0.0, 1.0, 1.0, 0.0, 0.0));

  CssTransform deferredMatrix;
  deferredMatrix.appendMatrix({CssMathScalar(1.0), CssMathScalar(0.0), CssMathScalar(0.0),
                               deferredTwo, CssMathScalar(inf), CssMathScalar(nan)});
  EXPECT_THAT(deferredMatrix.compute(referenceBox, defaultMetrics),
              TransformIs(1.0, 0.0, 0.0, 2.0, kMax, 0.0));
}

TEST(TransformParserCss, TryComputeDistinguishesOverflowFromAuthoredZeroScale) {
  const Box2d referenceBox = Box2d::FromXYWH(0, 0, 100, 100);
  const FontMetrics defaultMetrics;

  const auto parseTransform = [](std::string_view input) -> ParseResult<CssTransform> {
    const std::vector<css::ComponentValue> components = css::parser::ValueParser::Parse(input);
    return CssTransformParser::Parse(components);
  };

  auto zeroScale = parseTransform("scale(0)");
  ASSERT_THAT(zeroScale, NoParseError());
  EXPECT_THAT(zeroScale.result().tryCompute(referenceBox, defaultMetrics),
              testing::Optional(TransformEq(Transform2d::Scale(0.0, 0.0))));

  auto clampedTranslate = parseTransform("translate(1e308in, 0)");
  ASSERT_THAT(clampedTranslate, NoParseError());
  EXPECT_THAT(clampedTranslate.result().tryCompute(referenceBox, defaultMetrics),
              testing::Optional(
                  TransformEq(Transform2d::Translate(std::numeric_limits<double>::max(), 0.0))));

  auto clampedLiteralInchTranslate = parseTransform("translate(1e400in)");
  ASSERT_THAT(clampedLiteralInchTranslate, NoParseError());
  EXPECT_THAT(clampedLiteralInchTranslate.result().tryCompute(referenceBox, defaultMetrics),
              testing::Optional(
                  TransformEq(Transform2d::Translate(std::numeric_limits<double>::max(), 0.0))));

  // `appendTranslate` defers `Translate` elements rather than folding eagerly at parse time, so
  // `translate(1e400px) scale(2)` stays finite (`e = kMax`), whereas `scale(2) translate(1e400px)`
  // and `translate(1e400px) translate(1e400px)` overflow during `tryCompute()` / `compute()`.
  auto translateThenScale = parseTransform("translate(1e400px) scale(2)");
  ASSERT_THAT(translateThenScale, NoParseError());
  EXPECT_THAT(translateThenScale.result().tryCompute(referenceBox, defaultMetrics),
              testing::Optional(TransformIs(2, 0, 0, 2, std::numeric_limits<double>::max(), 0)));

  for (const std::string_view overflowInput :
       {"rotate(45deg) translate(1e308in, -1e308in)", "scale(1e200) translateX(1e200px)",
        "scale(1e200) translate(1em) scale(1e200)", "scale(2) translate(1e400px)",
        "translate(1e400px) translate(1e400px)"}) {
    SCOPED_TRACE(overflowInput);
    auto parsed = parseTransform(overflowInput);
    ASSERT_THAT(parsed, NoParseError());
    EXPECT_THAT(parsed.result().tryCompute(referenceBox, defaultMetrics),
                testing::Eq(std::nullopt));
    EXPECT_THAT(parsed.result().compute(referenceBox, defaultMetrics),
                TransformEq(Transform2d::Scale(0.0, 0.0)));
  }
}

TEST(TransformParserCss, IsConstantUnlessLengthsAreDeferred) {
  const auto isConstant = [](std::string_view str) {
    auto parsed = CssTransformParser::Parse(css::parser::ValueParser::Parse(str));
    EXPECT_THAT(parsed, NoParseError()) << str;
    return parsed.hasResult() && parsed.result().isConstant();
  };
  EXPECT_THAT(CssTransform().isConstant(), testing::IsTrue());
  EXPECT_THAT(isConstant("none"), testing::IsTrue());
  EXPECT_THAT(isConstant("scale(2) rotate(45deg) matrix(1, 0, 0, 1, 2, 3)"), testing::IsTrue());
  EXPECT_THAT(isConstant("translate(50%, 0)"), testing::IsFalse());
  EXPECT_THAT(isConstant("scale(2) translate(1em)"), testing::IsFalse());
}

}  // namespace donner::svg::parser
