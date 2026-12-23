#include "donner/svg/parser/AngleParser.h"

#include <cmath>

#include "donner/base/MathUtils.h"
#include "donner/css/parser/CssMathParser.h"

namespace donner::svg::parser {

namespace {

double ClampPeriodicAngleRadians(double radians) {
  // Beyond 2^53 turns, IEEE-754 double spacing exceeds 360deg; clamp out-of-range angles to a
  // multiple of 360deg (0rad modulo 2*pi) per CSS Values 4 section 5.
  constexpr double kMaxPeriodicAngleRadians = 9007199254740992.0 * 2.0 * MathConstants<double>::kPi;
  if (!std::isfinite(radians) || std::abs(radians) >= kMaxPeriodicAngleRadians) {
    return 0.0;
  }
  return radians;
}

CssMathScalar ScaleDegreesToRadians(CssMathScalar result) {
  if (result.isConstant()) {
    result.constantValue =
        ClampPeriodicAngleRadians(result.constantValue * MathConstants<double>::kDegToRad);
    return result;
  }
  std::vector<CssMathExpr::Instruction> instructions(result.expr->instructions().begin(),
                                                     result.expr->instructions().end());
  CssMathExpr::Instruction factor;
  factor.op = CssMathOp::PushNumber;
  factor.literal = MathConstants<double>::kDegToRad;
  instructions.push_back(factor);
  CssMathExpr::Instruction mul;
  mul.op = CssMathOp::Mul;
  instructions.push_back(mul);
  result.expr = CssMathExpr::Create(std::move(instructions));
  return result;
}

ParseResult<CssMathScalar> ParseMathAngleOrNumber(const css::ComponentValue& component,
                                                  AngleParseOptions options) {
  auto angle = css::parser::ParseMathAngleRadians(component);
  if (!angle.hasError()) {
    if (angle.result().isConstant()) {
      angle.result().constantValue = ClampPeriodicAngleRadians(angle.result().constantValue);
    }
    return angle;
  }
  if (options != AngleParseOptions::AllowNumbersInDegrees) {
    return angle;
  }
  auto num = css::parser::ParseMathNumber(component);
  if (!num.hasError()) {
    return ScaleDegreesToRadians(std::move(num.result()));
  }
  return angle;
}

ParseResult<CssMathScalar> ParseAngleDimension(const css::Token::Dimension& dimension,
                                               FileOffset offset) {
  if (dimension.suffixString.equalsLowercase("deg")) {
    return CssMathScalar(
        ClampPeriodicAngleRadians(dimension.value * MathConstants<double>::kDegToRad));
  }
  if (dimension.suffixString.equalsLowercase("grad")) {
    return CssMathScalar(
        ClampPeriodicAngleRadians(dimension.value * MathConstants<double>::kPi / 200.0));
  }
  if (dimension.suffixString.equalsLowercase("rad")) {
    return CssMathScalar(ClampPeriodicAngleRadians(dimension.value));
  }
  if (dimension.suffixString.equalsLowercase("turn")) {
    return CssMathScalar(
        ClampPeriodicAngleRadians(dimension.value * MathConstants<double>::kPi * 2.0));
  }
  ParseDiagnostic err;
  err.reason = "Unsupported angle unit '" + dimension.suffixString + "'";
  err.range = {offset, offset};
  return err;
}

}  // namespace

ParseResult<CssMathScalar> ParseAngleOrDeferred(const css::ComponentValue& component,
                                                AngleParseOptions options) {
  if (css::parser::IsMathFunction(component)) {
    return ParseMathAngleOrNumber(component, options);
  }

  if (const auto* dimension = component.tryGetToken<css::Token::Dimension>()) {
    return ParseAngleDimension(*dimension, component.sourceOffset());
  }
  if (const auto* number = component.tryGetToken<css::Token::Number>()) {
    if (options == AngleParseOptions::AllowNumbersInDegrees) {
      return CssMathScalar(
          ClampPeriodicAngleRadians(number->value * MathConstants<double>::kDegToRad));
    }
    if (options == AngleParseOptions::AllowBareZero && number->valueString == "0") {
      return CssMathScalar(0.0);
    }
  }

  ParseDiagnostic err;
  err.reason = "Invalid angle";
  err.range = {component.sourceOffset(), component.sourceOffset()};
  return err;
}

ParseResult<double> ParseAngle(const css::ComponentValue& component, AngleParseOptions options) {
  auto parsed = ParseAngleOrDeferred(component, options);
  if (parsed.hasError()) {
    return parsed.error();
  }
  if (!parsed.result().isConstant()) {
    ParseDiagnostic err;
    err.reason = "Context-dependent math expression not supported in constant angle";
    err.range = {component.sourceOffset(), component.sourceOffset()};
    return err;
  }
  return parsed.result().constantValue;
}

}  // namespace donner::svg::parser
