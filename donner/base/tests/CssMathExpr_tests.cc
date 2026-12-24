#include "donner/base/CssMathExpr.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <cmath>
#include <limits>
#include <numbers>

#include "donner/base/Length.h"

namespace donner {

namespace {

using ::testing::DoubleEq;
using ::testing::DoubleNear;

CssMathExpr::Instruction Num(double v) {
  CssMathExpr::Instruction inst;
  inst.op = CssMathOp::PushNumber;
  inst.literal = v;
  return inst;
}

CssMathExpr::Instruction Pct(double v) {
  CssMathExpr::Instruction inst;
  inst.op = CssMathOp::PushPercentLength;
  inst.literal = v;
  return inst;
}

CssMathExpr::Instruction Rel(double v, LengthUnit unit) {
  CssMathExpr::Instruction inst;
  inst.op = CssMathOp::PushRelativeLength;
  inst.literal = v;
  inst.unit = unit;
  return inst;
}

CssMathExpr::Instruction Op(CssMathOp op, uint16_t arity = 0, uint8_t flags = 0,
                            CssRoundStrategy strategy = CssRoundStrategy::Nearest) {
  CssMathExpr::Instruction inst;
  inst.op = op;
  inst.arity = arity;
  inst.flags = flags;
  inst.roundStrategy = strategy;
  return inst;
}

TEST(CssMathExprTest, BasicArithmeticAndRelativeUnits) {
  // calc(8px + 0.5lh + 10%)
  auto expr = CssMathExpr::Create(
      {Num(8.0), Rel(0.5, LengthUnit::Lh), Op(CssMathOp::Add), Pct(10.0), Op(CssMathOp::Add)});
  EXPECT_FALSE(expr->isConstant());
  EXPECT_TRUE(expr->usesPercentage());
  EXPECT_TRUE(expr->usesRelativeLength());
  EXPECT_TRUE(expr->usesFontMetricUnit());
  EXPECT_FALSE(expr->usesViewportUnit());

  FontMetrics metrics;
  metrics.fontSize = 16.0;
  metrics.lhPx = 20.0;
  const Box2d viewBox(Vector2d::Zero(), Vector2d(200.0, 100.0));

  const Lengthd len = Lengthd::FromMathExpr(expr);
  EXPECT_TRUE(len.hasMathExpr());
  EXPECT_TRUE(len.usesPercentage());
  EXPECT_FALSE(len.isAbsoluteSize());
  EXPECT_THAT(len.toPixels(viewBox, metrics, Lengthd::Extent::X), DoubleNear(38.0, 1e-9));
  EXPECT_THAT(len.toPixels(viewBox, metrics, Lengthd::Extent::Y), DoubleNear(28.0, 1e-9));
}

TEST(CssMathExprTest, MinMaxClampAndNaNPropagation) {
  const double nan = std::numeric_limits<double>::quiet_NaN();
  // min(10, 4, 7) = 4
  auto minExpr = CssMathExpr::Create({Num(10.0), Num(4.0), Num(7.0), Op(CssMathOp::Min, 3)});
  EXPECT_THAT(minExpr->evaluateConstant(), DoubleEq(4.0));

  // max(10, NaN) -> NaN -> censored to 0 at top level.
  auto maxNan = CssMathExpr::Create({Num(10.0), Num(nan), Op(CssMathOp::Max, 2)});
  EXPECT_THAT(maxNan->evaluateConstant(), DoubleEq(0.0));

  // clamp(20, 15, 10) -> min wins over max -> 20.
  auto clampInverted = CssMathExpr::Create({Num(20.0), Num(15.0), Num(10.0), Op(CssMathOp::Clamp)});
  EXPECT_THAT(clampInverted->evaluateConstant(), DoubleEq(20.0));

  // clamp(none, 15, 10) -> 10; clamp(20, 15, none) -> 20.
  auto clampMinNone = CssMathExpr::Create(
      {Num(15.0), Num(10.0), Op(CssMathOp::Clamp, 0, CssMathExpr::kClampMinNone)});
  EXPECT_THAT(clampMinNone->evaluateConstant(), DoubleEq(10.0));

  auto clampMaxNone = CssMathExpr::Create(
      {Num(20.0), Num(15.0), Op(CssMathOp::Clamp, 0, CssMathExpr::kClampMaxNone)});
  EXPECT_THAT(clampMaxNone->evaluateConstant(), DoubleEq(20.0));
}

TEST(CssMathExprTest, RoundModRemSemantics) {
  // CSS Values 4 nearest tie-breaking goes toward +infinity:
  // round(nearest, 2.5, 1) == 3, round(nearest, -2.5, 1) == -2.
  auto tiePos = CssMathExpr::Create(
      {Num(2.5), Num(1.0), Op(CssMathOp::Round, 0, 0, CssRoundStrategy::Nearest)});
  EXPECT_THAT(tiePos->evaluateConstant(), DoubleEq(3.0));

  auto tieNeg = CssMathExpr::Create(
      {Num(-2.5), Num(1.0), Op(CssMathOp::Round, 0, 0, CssRoundStrategy::Nearest)});
  EXPECT_THAT(tieNeg->evaluateConstant(), DoubleEq(-2.0));

  auto up =
      CssMathExpr::Create({Num(1.1), Num(2.0), Op(CssMathOp::Round, 0, 0, CssRoundStrategy::Up)});
  EXPECT_THAT(up->evaluateConstant(), DoubleEq(2.0));

  auto down = CssMathExpr::Create(
      {Num(-1.1), Num(2.0), Op(CssMathOp::Round, 0, 0, CssRoundStrategy::Down)});
  EXPECT_THAT(down->evaluateConstant(), DoubleEq(-2.0));

  auto toZero = CssMathExpr::Create(
      {Num(-3.9), Num(2.0), Op(CssMathOp::Round, 0, 0, CssRoundStrategy::ToZero)});
  EXPECT_THAT(toZero->evaluateConstant(), DoubleEq(-2.0));

  // mod(-10, 3) == 2 (sign of divisor); rem(-10, 3) == -1 (sign of dividend).
  auto modNeg = CssMathExpr::Create({Num(-10.0), Num(3.0), Op(CssMathOp::Mod)});
  EXPECT_THAT(modNeg->evaluateConstant(), DoubleEq(2.0));

  auto remNeg = CssMathExpr::Create({Num(-10.0), Num(3.0), Op(CssMathOp::Rem)});
  EXPECT_THAT(remNeg->evaluateConstant(), DoubleEq(-1.0));
}

TEST(CssMathExprTest, TrigExpSignAndTopLevelClamping) {
  auto sinExpr = CssMathExpr::Create({Num(std::numbers::pi / 2.0), Op(CssMathOp::Sin)});
  EXPECT_THAT(sinExpr->evaluateConstant(), DoubleNear(1.0, 1e-12));

  auto atan2Expr = CssMathExpr::Create({Num(10.0), Num(10.0), Op(CssMathOp::Atan2)});
  EXPECT_THAT(atan2Expr->evaluateConstant(), DoubleNear(45.0, 1e-12));

  auto sinAngleExpr = CssMathExpr::Create(
      {Num(90.0), Op(CssMathOp::Sin, /*arity=*/0, CssMathExpr::kAngleArgument)});
  EXPECT_THAT(sinAngleExpr->evaluateConstant(), DoubleNear(1.0, 1e-12));

  auto hypotExpr = CssMathExpr::Create({Num(3.0), Num(4.0), Op(CssMathOp::Hypot, 2)});
  EXPECT_THAT(hypotExpr->evaluateConstant(), DoubleNear(5.0, 1e-12));

  auto logBaseExpr = CssMathExpr::Create({Num(8.0), Num(2.0), Op(CssMathOp::LogBase)});
  EXPECT_THAT(logBaseExpr->evaluateConstant(), DoubleNear(3.0, 1e-12));

  auto signExpr = CssMathExpr::Create({Num(-42.0), Op(CssMathOp::Sign)});
  EXPECT_THAT(signExpr->evaluateConstant(), DoubleEq(-1.0));

  // Top-level range clamping: calc(-5px) on a non-negative property clamps to 0.
  auto clamped = CssMathExpr::Create({Num(-5.0)}, 0.0, std::numeric_limits<double>::infinity());
  EXPECT_THAT(clamped->evaluateConstant(), DoubleEq(0.0));

  // Nested 1 / (1 / 0) = 1 / +inf = 0 (no premature clamping inside sub-expressions).
  auto nestedInf =
      CssMathExpr::Create({Num(1.0), Num(1.0), Num(0.0), Op(CssMathOp::Div), Op(CssMathOp::Div)});
  EXPECT_THAT(nestedInf->evaluateConstant(), DoubleEq(0.0));
}

TEST(CssMathExprTest, BindDeclaringLengths) {
  // calc(2em + 1rem + 50% + 1lh)
  auto expr = CssMathExpr::Create({Rel(2.0, LengthUnit::Em), Rel(1.0, LengthUnit::Rem),
                                   Op(CssMathOp::Add), Pct(50.0), Op(CssMathOp::Add),
                                   Rel(1.0, LengthUnit::Lh), Op(CssMathOp::Add)});
  auto bound = expr->bindDeclaringLengths(/*emPx=*/20.0, /*remPx=*/16.0,
                                          /*percentBasePx=*/20.0, /*parentLhPx=*/24.0);
  EXPECT_TRUE(bound->isConstant());
  EXPECT_THAT(bound->evaluateConstant(), DoubleNear(40.0 + 16.0 + 10.0 + 24.0, 1e-9));
}

}  // namespace

}  // namespace donner
