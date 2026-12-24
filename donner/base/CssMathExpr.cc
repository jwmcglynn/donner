#include "donner/base/CssMathExpr.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <string>

#include "donner/base/FormatNumber.h"
#include "donner/base/MathUtils.h"
#include "donner/base/SmallVector.h"

namespace donner {

namespace {

double CssMin(double a, double b) {
  if (std::isnan(a) || std::isnan(b)) {
    return std::numeric_limits<double>::quiet_NaN();
  }
  if (a == 0.0 && b == 0.0) {
    // Preserve -0.0 when either operand is -0.0.
    return (std::signbit(a) || std::signbit(b)) ? -0.0 : 0.0;
  }
  return a < b ? a : b;
}

double CssMax(double a, double b) {
  if (std::isnan(a) || std::isnan(b)) {
    return std::numeric_limits<double>::quiet_NaN();
  }
  if (a == 0.0 && b == 0.0) {
    // Preserve +0.0 when either operand is +0.0.
    return (std::signbit(a) && std::signbit(b)) ? -0.0 : 0.0;
  }
  return a > b ? a : b;
}

double CssRoundInfiniteStep(CssRoundStrategy strategy, double a) {
  switch (strategy) {
    case CssRoundStrategy::Nearest:
    case CssRoundStrategy::ToZero: return std::copysign(0.0, a);
    case CssRoundStrategy::Up:
      if (a > 0.0) {
        return std::numeric_limits<double>::infinity();
      }
      return a < 0.0 ? -0.0 : a;
    case CssRoundStrategy::Down:
      if (a < 0.0) {
        return -std::numeric_limits<double>::infinity();
      }
      return a > 0.0 ? 0.0 : a;
  }
  UTILS_UNREACHABLE();
}

double CssRoundFinite(CssRoundStrategy strategy, double a, double b) {
  const double step = std::abs(b);
  const double lowerB = std::floor(a / step) * step;
  double upperB = std::ceil(a / step) * step;
  // Preserve -0.0 when rounding a negative value upward to zero.
  if (upperB == 0.0 && a < 0.0) {
    upperB = -0.0;
  }

  switch (strategy) {
    case CssRoundStrategy::Up: return upperB;
    case CssRoundStrategy::Down: return lowerB;
    case CssRoundStrategy::ToZero: return a < 0.0 ? upperB : lowerB;
    case CssRoundStrategy::Nearest: {
      const double distUp = std::abs(upperB - a);
      const double distDown = std::abs(a - lowerB);
      // CSS Values 4 §10.4: ties break toward +infinity (upperB).
      return distUp <= distDown ? upperB : lowerB;
    }
  }
  UTILS_UNREACHABLE();
}

double CssRound(CssRoundStrategy strategy, double a, double b) {
  if (std::isnan(a) || std::isnan(b) || b == 0.0 || (!std::isfinite(a) && !std::isfinite(b))) {
    return std::numeric_limits<double>::quiet_NaN();
  }
  if (!std::isfinite(a)) {
    return a;
  }
  if (!std::isfinite(b)) {
    return CssRoundInfiniteStep(strategy, a);
  }
  return CssRoundFinite(strategy, a, b);
}

double CssRem(double a, double b) {
  if (std::isnan(a) || std::isnan(b) || b == 0.0 || !std::isfinite(a)) {
    return std::numeric_limits<double>::quiet_NaN();
  }
  if (!std::isfinite(b)) {
    return a;
  }
  return std::fmod(a, b);
}

double CssModInfiniteStep(double a, double b) {
  if (a != 0.0 && std::signbit(a) != std::signbit(b)) {
    return std::numeric_limits<double>::quiet_NaN();
  }
  return a == 0.0 ? std::copysign(0.0, b) : a;
}

double CssMod(double a, double b) {
  if (std::isnan(a) || std::isnan(b) || b == 0.0 || !std::isfinite(a)) {
    return std::numeric_limits<double>::quiet_NaN();
  }
  if (!std::isfinite(b)) {
    return CssModInfiniteStep(a, b);
  }
  double r = std::fmod(a, b);
  if (r != 0.0 && std::signbit(r) != std::signbit(b)) {
    r += b;
  }
  return r == 0.0 ? std::copysign(0.0, b) : r;
}

double CssSign(double x) {
  if (std::isnan(x) || x == 0.0) {
    return x;
  }
  return x > 0.0 ? 1.0 : -1.0;
}

double ClampTopLevel(double value, double minClamp, double maxClamp) {
  if (std::isnan(value)) {
    value = 0.0;
  }
  const double effectiveMin = std::max(minClamp, std::numeric_limits<double>::lowest());
  const double effectiveMax = std::min(maxClamp, std::numeric_limits<double>::max());
  if (value <= effectiveMin) {
    return effectiveMin;
  }
  if (value >= effectiveMax) {
    return effectiveMax;
  }
  return value;
}

bool ExactDoubleEqual(double a, double b) {
  if (std::isnan(a) && std::isnan(b)) {
    return true;
  }
  return a == b;
}

}  // namespace

UTILS_NOINLINE void CssMathExprPtr::Retain(const CssMathExpr* expr) noexcept {
  expr->refCount_.fetch_add(1, std::memory_order_relaxed);
}

UTILS_NOINLINE void CssMathExprPtr::Release(const CssMathExpr* expr) noexcept {
  if (expr->refCount_.fetch_sub(1, std::memory_order_acq_rel) == 1) {
    delete expr;
  }
}

bool CssMathExpr::Instruction::operator==(const Instruction& other) const {
  return op == other.op && unit == other.unit && roundStrategy == other.roundStrategy &&
         flags == other.flags && arity == other.arity && ExactDoubleEqual(literal, other.literal);
}

std::partial_ordering CssMathExpr::Instruction::operator<=>(const Instruction& other) const {
  if (auto cmp = op <=> other.op; cmp != 0) {
    return cmp;
  }
  if (auto cmp = unit <=> other.unit; cmp != 0) {
    return cmp;
  }
  if (auto cmp = roundStrategy <=> other.roundStrategy; cmp != 0) {
    return cmp;
  }
  if (auto cmp = flags <=> other.flags; cmp != 0) {
    return cmp;
  }
  if (auto cmp = arity <=> other.arity; cmp != 0) {
    return cmp;
  }
  if (std::isnan(literal) && std::isnan(other.literal)) {
    return std::partial_ordering::equivalent;
  }
  return literal <=> other.literal;
}

CssMathExpr::CssMathExpr(std::vector<Instruction> instructions, double minClamp, double maxClamp)
    : instructions_(std::move(instructions)), minClamp_(minClamp), maxClamp_(maxClamp) {
  for (const Instruction& inst : instructions_) {
    if (inst.op == CssMathOp::PushPercentLength) {
      usesPercentage_ = true;
    } else if (inst.op == CssMathOp::PushRelativeLength) {
      usesRelativeLength_ = true;
      if (IsViewportLengthUnit(inst.unit)) {
        usesViewportUnit_ = true;
      }
      if (IsFontMetricLengthUnit(inst.unit)) {
        usesFontMetricUnit_ = true;
      }
    }
  }
}

CssMathExprPtr CssMathExpr::Create(std::vector<Instruction> instructions, double minClamp,
                                   double maxClamp) {
  return CssMathExprPtr::Adopt(new CssMathExpr(std::move(instructions), minClamp, maxClamp));
}

double CssMathExpr::evaluateConstant() const {
  return evaluate(Box2d::CreateEmpty(Vector2d()), FontMetrics(), LengthExtent::Mixed);
}

namespace {

using EvalStack = SmallVector<double, 16>;

double PopEval(EvalStack& stack) {
  if (stack.empty()) {
    return std::numeric_limits<double>::quiet_NaN();
  }
  const double val = stack[stack.size() - 1];
  stack.pop_back();
  return val;
}

void EvalVariadicReduce(EvalStack& stack, uint16_t arity, double (*fn)(double, double)) {
  if (arity == 0 || stack.size() < arity) {
    stack.push_back(std::numeric_limits<double>::quiet_NaN());
    return;
  }
  double acc = PopEval(stack);
  for (uint16_t i = 1; i < arity; ++i) {
    acc = fn(PopEval(stack), acc);
  }
  stack.push_back(acc);
}

void EvalClamp(EvalStack& stack, uint8_t flags) {
  const bool minNone = (flags & CssMathExpr::kClampMinNone) != 0;
  const bool maxNone = (flags & CssMathExpr::kClampMaxNone) != 0;
  const double maxVal = maxNone ? 0.0 : PopEval(stack);
  const double val = PopEval(stack);
  const double minVal = minNone ? 0.0 : PopEval(stack);
  double res = maxNone ? val : CssMin(val, maxVal);
  if (!minNone) {
    res = CssMax(minVal, res);
  }
  stack.push_back(res);
}

void EvalHypot(EvalStack& stack, uint16_t arity) {
  if (arity == 0 || stack.size() < arity) {
    stack.push_back(std::numeric_limits<double>::quiet_NaN());
    return;
  }
  SmallVector<double, 8> vals;
  vals.resize(arity);
  bool hasNaN = false;
  bool hasInf = false;
  double maxAbs = 0.0;
  for (uint16_t i = 0; i < arity; ++i) {
    const double v = PopEval(stack);
    vals[i] = v;
    hasNaN |= std::isnan(v);
    hasInf |= !std::isnan(v) && !std::isfinite(v);
    if (std::isfinite(v)) {
      maxAbs = std::max(maxAbs, std::abs(v));
    }
  }
  if (hasNaN) {
    stack.push_back(std::numeric_limits<double>::quiet_NaN());
    return;
  }
  if (hasInf) {
    stack.push_back(std::numeric_limits<double>::infinity());
    return;
  }
  if (maxAbs == 0.0) {
    stack.push_back(0.0);
    return;
  }
  double sumSq = 0.0;
  for (uint16_t i = 0; i < arity; ++i) {
    const double scaled = vals[i] / maxAbs;
    sumSq += scaled * scaled;
  }
  stack.push_back(maxAbs * std::sqrt(sumSq));
}

bool EvalArithmeticOrCompareOp(EvalStack& stack, const CssMathExpr::Instruction& inst) {
  switch (inst.op) {
    case CssMathOp::Add: {
      const double b = PopEval(stack);
      stack.push_back(PopEval(stack) + b);
      return true;
    }
    case CssMathOp::Sub: {
      const double b = PopEval(stack);
      stack.push_back(PopEval(stack) - b);
      return true;
    }
    case CssMathOp::Mul: {
      const double b = PopEval(stack);
      stack.push_back(PopEval(stack) * b);
      return true;
    }
    case CssMathOp::Div: {
      const double b = PopEval(stack);
      stack.push_back(PopEval(stack) / b);
      return true;
    }
    case CssMathOp::Neg: stack.push_back(-PopEval(stack)); return true;
    case CssMathOp::Min: EvalVariadicReduce(stack, inst.arity, CssMin); return true;
    case CssMathOp::Max: EvalVariadicReduce(stack, inst.arity, CssMax); return true;
    case CssMathOp::Clamp: EvalClamp(stack, inst.flags); return true;
    default: return false;
  }
}

/// Pops the operand of `sin()`, `cos()` or `tan()` and returns it in radians.
double PopTrigOperand(EvalStack& stack, uint8_t flags) {
  const double value = PopEval(stack);
  return (flags & CssMathExpr::kAngleArgument) != 0 ? value * MathConstants<double>::kDegToRad
                                                    : value;
}

bool EvalSteppedOrTrigOp(EvalStack& stack, const CssMathExpr::Instruction& inst) {
  switch (inst.op) {
    case CssMathOp::Round: {
      const double b = PopEval(stack);
      stack.push_back(CssRound(inst.roundStrategy, PopEval(stack), b));
      return true;
    }
    case CssMathOp::Mod: {
      const double b = PopEval(stack);
      stack.push_back(CssMod(PopEval(stack), b));
      return true;
    }
    case CssMathOp::Rem: {
      const double b = PopEval(stack);
      stack.push_back(CssRem(PopEval(stack), b));
      return true;
    }
    case CssMathOp::Sin: stack.push_back(std::sin(PopTrigOperand(stack, inst.flags))); return true;
    case CssMathOp::Cos: stack.push_back(std::cos(PopTrigOperand(stack, inst.flags))); return true;
    case CssMathOp::Tan: stack.push_back(std::tan(PopTrigOperand(stack, inst.flags))); return true;
    case CssMathOp::Asin:
      stack.push_back(std::asin(PopEval(stack)) * MathConstants<double>::kRadToDeg);
      return true;
    case CssMathOp::Acos:
      stack.push_back(std::acos(PopEval(stack)) * MathConstants<double>::kRadToDeg);
      return true;
    case CssMathOp::Atan:
      stack.push_back(std::atan(PopEval(stack)) * MathConstants<double>::kRadToDeg);
      return true;
    default: return false;
  }
}

void EvalExponentialOrSignOp(EvalStack& stack, const CssMathExpr::Instruction& inst) {
  switch (inst.op) {
    case CssMathOp::Atan2: {
      const double x = PopEval(stack);
      stack.push_back(std::atan2(PopEval(stack), x) * MathConstants<double>::kRadToDeg);
      return;
    }
    case CssMathOp::Pow: {
      const double y = PopEval(stack);
      stack.push_back(std::pow(PopEval(stack), y));
      return;
    }
    case CssMathOp::Sqrt: stack.push_back(std::sqrt(PopEval(stack))); return;
    case CssMathOp::Hypot: EvalHypot(stack, inst.arity); return;
    case CssMathOp::Log: stack.push_back(std::log(PopEval(stack))); return;
    case CssMathOp::LogBase: {
      const double base = PopEval(stack);
      stack.push_back(std::log(PopEval(stack)) / std::log(base));
      return;
    }
    case CssMathOp::Exp: stack.push_back(std::exp(PopEval(stack))); return;
    case CssMathOp::Abs: stack.push_back(std::abs(PopEval(stack))); return;
    case CssMathOp::Sign: stack.push_back(CssSign(PopEval(stack))); return;
    default: UTILS_UNREACHABLE();
  }
}

void ExecuteInstruction(EvalStack& stack, const CssMathExpr::Instruction& inst,
                        const Box2d& viewBox, const FontMetrics& fontMetrics, LengthExtent extent) {
  if (inst.op == CssMathOp::PushNumber || inst.op == CssMathOp::PushCanonicalAngle) {
    stack.push_back(inst.literal);
  } else if (inst.op == CssMathOp::PushPercentLength) {
    stack.push_back(
        ResolveLengthUnitToPixels(inst.literal, LengthUnit::Percent, viewBox, fontMetrics, extent));
  } else if (inst.op == CssMathOp::PushRelativeLength) {
    stack.push_back(
        ResolveLengthUnitToPixels(inst.literal, inst.unit, viewBox, fontMetrics, extent));
  } else if (!EvalArithmeticOrCompareOp(stack, inst) && !EvalSteppedOrTrigOp(stack, inst)) {
    EvalExponentialOrSignOp(stack, inst);
  }
}

struct FormattedExpr {
  std::string text;
  int precedence = 3;  // 3 = atom/function, 2 = * or /, 1 = + or -
  bool isFunction = false;
};

using FormattedStack = SmallVector<FormattedExpr, 16>;

FormattedExpr PopFormatted(FormattedStack& stack) {
  if (stack.empty()) {
    return FormattedExpr{"0", 3, false};
  }
  FormattedExpr value = std::move(stack[stack.size() - 1]);
  stack.pop_back();
  return value;
}

std::string FormatCssNumber(double value) {
  if (std::isnan(value)) {
    return "NaN";
  }
  if (std::isinf(value)) {
    return std::signbit(value) ? "-infinity" : "infinity";
  }
  return detail::FormatNumberForSVG(value);
}

std::string WrapForPrecedence(const FormattedExpr& expr, int minPrecedence) {
  if (expr.precedence < minPrecedence) {
    return "(" + expr.text + ")";
  }
  return expr.text;
}

const char* RoundStrategyName(CssRoundStrategy strategy) {
  constexpr std::array<const char*, 4> kNames = {"nearest", "up", "down", "to-zero"};
  const auto index = static_cast<size_t>(strategy);
  return index < kNames.size() ? kNames[index] : "nearest";
}

const char* UnaryMathFunctionName(CssMathOp op) {
  constexpr std::array<std::pair<CssMathOp, const char*>, 11> kUnaryNames = {{
      {CssMathOp::Sin, "sin"},
      {CssMathOp::Cos, "cos"},
      {CssMathOp::Tan, "tan"},
      {CssMathOp::Asin, "asin"},
      {CssMathOp::Acos, "acos"},
      {CssMathOp::Atan, "atan"},
      {CssMathOp::Sqrt, "sqrt"},
      {CssMathOp::Log, "log"},
      {CssMathOp::Exp, "exp"},
      {CssMathOp::Abs, "abs"},
      {CssMathOp::Sign, "sign"},
  }};
  for (const auto& [candidate, name] : kUnaryNames) {
    if (candidate == op) {
      return name;
    }
  }
  return nullptr;
}

bool TryFormatPushExpr(FormattedStack& stack, const CssMathExpr::Instruction& inst) {
  if (inst.op == CssMathOp::PushNumber) {
    std::string text = FormatCssNumber(inst.literal);
    if (std::isfinite(inst.literal) && inst.unit != LengthUnit::None) {
      text += LengthUnitSuffix(inst.unit);
    }
    stack.push_back(FormattedExpr{std::move(text), 3, false});
    return true;
  }
  if (inst.op == CssMathOp::PushCanonicalAngle) {
    std::string text = FormatCssNumber(inst.literal);
    if (std::isfinite(inst.literal)) {
      text += "deg";
    }
    stack.push_back(FormattedExpr{std::move(text), 3, false});
    return true;
  }
  if (inst.op == CssMathOp::PushPercentLength) {
    stack.push_back(FormattedExpr{FormatCssNumber(inst.literal) + "%", 3, false});
    return true;
  }
  if (inst.op == CssMathOp::PushRelativeLength) {
    std::string text = FormatCssNumber(inst.literal);
    text += LengthUnitSuffix(inst.unit);
    stack.push_back(FormattedExpr{std::move(text), 3, false});
    return true;
  }
  return false;
}

bool TryFormatArithmeticExpr(FormattedStack& stack, CssMathOp op) {
  if (op == CssMathOp::Neg) {
    const FormattedExpr arg = PopFormatted(stack);
    stack.push_back(FormattedExpr{"-1 * " + WrapForPrecedence(arg, 2), 2, false});
    return true;
  }
  if (op == CssMathOp::Add || op == CssMathOp::Sub) {
    const FormattedExpr rhs = PopFormatted(stack);
    const FormattedExpr lhs = PopFormatted(stack);
    const std::string rhsText = op == CssMathOp::Sub ? WrapForPrecedence(rhs, 2) : rhs.text;
    const char* symbol = op == CssMathOp::Add ? " + " : " - ";
    stack.push_back(FormattedExpr{lhs.text + symbol + rhsText, 1, false});
    return true;
  }
  if (op == CssMathOp::Mul || op == CssMathOp::Div) {
    const FormattedExpr rhs = PopFormatted(stack);
    const FormattedExpr lhs = PopFormatted(stack);
    const int rhsMinPrec = op == CssMathOp::Div ? 3 : 2;
    const char* symbol = op == CssMathOp::Mul ? " * " : " / ";
    stack.push_back(FormattedExpr{
        WrapForPrecedence(lhs, 2) + symbol + WrapForPrecedence(rhs, rhsMinPrec), 2, false});
    return true;
  }
  return false;
}

bool TryFormatVariadicExpr(FormattedStack& stack, const CssMathExpr::Instruction& inst) {
  if (inst.op != CssMathOp::Min && inst.op != CssMathOp::Max && inst.op != CssMathOp::Hypot) {
    return false;
  }
  const size_t count = inst.arity;
  SmallVector<std::string, 8> args;
  args.resize(count);
  for (size_t i = count; i > 0; --i) {
    args[i - 1] = PopFormatted(stack).text;
  }
  const char* fn =
      inst.op == CssMathOp::Min ? "min(" : (inst.op == CssMathOp::Max ? "max(" : "hypot(");
  std::string out = fn;
  for (size_t i = 0; i < count; ++i) {
    if (i > 0) {
      out += ", ";
    }
    out += args[i];
  }
  out.push_back(')');
  stack.push_back(FormattedExpr{std::move(out), 3, true});
  return true;
}

bool TryFormatClampExpr(FormattedStack& stack, const CssMathExpr::Instruction& inst) {
  if (inst.op != CssMathOp::Clamp) {
    return false;
  }
  const bool maxNone = (inst.flags & CssMathExpr::kClampMaxNone) != 0;
  const bool minNone = (inst.flags & CssMathExpr::kClampMinNone) != 0;
  const std::string maxText = maxNone ? "none" : PopFormatted(stack).text;
  const std::string valText = PopFormatted(stack).text;
  const std::string minText = minNone ? "none" : PopFormatted(stack).text;
  stack.push_back(
      FormattedExpr{"clamp(" + minText + ", " + valText + ", " + maxText + ")", 3, true});
  return true;
}

bool TryFormatBinaryFnExpr(FormattedStack& stack, const CssMathExpr::Instruction& inst) {
  if (inst.op == CssMathOp::Round) {
    const std::string b = PopFormatted(stack).text;
    const std::string a = PopFormatted(stack).text;
    stack.push_back(FormattedExpr{
        std::string("round(") + RoundStrategyName(inst.roundStrategy) + ", " + a + ", " + b + ")",
        3, true});
    return true;
  }
  const char* fn = nullptr;
  switch (inst.op) {
    case CssMathOp::Mod: fn = "mod"; break;
    case CssMathOp::Rem: fn = "rem"; break;
    case CssMathOp::Atan2: fn = "atan2"; break;
    case CssMathOp::Pow: fn = "pow"; break;
    case CssMathOp::LogBase: fn = "log"; break;
    default: return false;
  }
  const std::string rhs = PopFormatted(stack).text;
  const std::string lhs = PopFormatted(stack).text;
  stack.push_back(FormattedExpr{std::string(fn) + "(" + lhs + ", " + rhs + ")", 3, true});
  return true;
}

void FormatInstruction(FormattedStack& stack, const CssMathExpr::Instruction& inst) {
  if (TryFormatPushExpr(stack, inst) || TryFormatArithmeticExpr(stack, inst.op) ||
      TryFormatVariadicExpr(stack, inst) || TryFormatClampExpr(stack, inst) ||
      TryFormatBinaryFnExpr(stack, inst)) {
    return;
  }
  if (const char* unaryFn = UnaryMathFunctionName(inst.op)) {
    const std::string arg = PopFormatted(stack).text;
    stack.push_back(FormattedExpr{std::string(unaryFn) + "(" + arg + ")", 3, true});
  }
}

}  // namespace

double CssMathExpr::evaluate(const Box2d& viewBox, const FontMetrics& fontMetrics,
                             LengthExtent extent) const {
  EvalStack stack;
  for (const Instruction& inst : instructions_) {
    ExecuteInstruction(stack, inst, viewBox, fontMetrics, extent);
  }

  const double top = stack.empty() ? 0.0 : stack[stack.size() - 1];
  return ClampTopLevel(top, minClamp_, maxClamp_);
}

CssMathExprPtr CssMathExpr::withClamp(double minVal, double maxVal) const {
  const double newMin = std::max(minClamp_, minVal);
  const double newMax = std::min(maxClamp_, maxVal);
  return Create(instructions_, newMin, newMax);
}

CssMathExprPtr CssMathExpr::bindDeclaringLengths(double emPx, double remPx,
                                                 std::optional<double> percentBasePx,
                                                 std::optional<double> parentLhPx) const {
  std::vector<Instruction> bound = instructions_;
  for (Instruction& inst : bound) {
    if (inst.op == CssMathOp::PushRelativeLength) {
      if (inst.unit == LengthUnit::Em) {
        inst.op = CssMathOp::PushNumber;
        inst.unit = LengthUnit::Px;
        inst.literal *= emPx;
      } else if (inst.unit == LengthUnit::Rem) {
        inst.op = CssMathOp::PushNumber;
        inst.unit = LengthUnit::Px;
        inst.literal *= remPx;
      } else if (inst.unit == LengthUnit::Lh && parentLhPx.has_value()) {
        inst.op = CssMathOp::PushNumber;
        inst.unit = LengthUnit::Px;
        inst.literal *= *parentLhPx;
      }
    } else if (inst.op == CssMathOp::PushPercentLength && percentBasePx.has_value()) {
      inst.op = CssMathOp::PushNumber;
      inst.unit = LengthUnit::Px;
      inst.literal = inst.literal * (*percentBasePx) / 100.0;
    }
  }
  return Create(std::move(bound), minClamp_, maxClamp_);
}

RcString CssMathExpr::toCssText() const {
  FormattedStack stack;
  for (const Instruction& inst : instructions_) {
    FormatInstruction(stack, inst);
  }
  if (stack.empty()) {
    return RcString("calc(0)");
  }
  const FormattedExpr& top = stack[stack.size() - 1];
  if (top.isFunction) {
    return RcString(top.text);
  }
  return RcString("calc(" + top.text + ")");
}

bool CssMathExpr::operator==(const CssMathExpr& other) const {
  return ExactDoubleEqual(minClamp_, other.minClamp_) &&
         ExactDoubleEqual(maxClamp_, other.maxClamp_) && instructions_ == other.instructions_;
}

std::partial_ordering CssMathExpr::operator<=>(const CssMathExpr& other) const {
  if (auto cmp = minClamp_ <=> other.minClamp_; cmp != 0) {
    return cmp;
  }
  if (auto cmp = maxClamp_ <=> other.maxClamp_; cmp != 0) {
    return cmp;
  }
  if (instructions_.size() != other.instructions_.size()) {
    return instructions_.size() <=> other.instructions_.size();
  }
  for (size_t i = 0; i < instructions_.size(); ++i) {
    if (auto cmp = instructions_[i] <=> other.instructions_[i]; cmp != 0) {
      return cmp;
    }
  }
  return std::partial_ordering::equivalent;
}

}  // namespace donner
