#include "donner/css/parser/CssMathParser.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <numbers>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

#include "donner/base/CompileTimeMap.h"
#include "donner/base/MathUtils.h"
#include "donner/base/StringUtils.h"

namespace donner::css::parser {

namespace {

constexpr size_t kMaxMathAstNodes = 512;
constexpr size_t kMaxMathRecursionDepth = 64;

enum class MathFuncKind : uint8_t {
  Calc,
  Min,
  Max,
  Clamp,
  Round,
  Mod,
  Rem,
  Sin,
  Cos,
  Tan,
  Asin,
  Acos,
  Atan,
  Atan2,
  Pow,
  Sqrt,
  Hypot,
  Log,
  Exp,
  Abs,
  Sign,
};

constexpr std::array<std::pair<std::string_view, MathFuncKind>, 21> kMathFunctions{{
    {"abs", MathFuncKind::Abs},      //
    {"acos", MathFuncKind::Acos},    //
    {"asin", MathFuncKind::Asin},    //
    {"atan", MathFuncKind::Atan},    //
    {"atan2", MathFuncKind::Atan2},  //
    {"calc", MathFuncKind::Calc},    //
    {"clamp", MathFuncKind::Clamp},  //
    {"cos", MathFuncKind::Cos},      //
    {"exp", MathFuncKind::Exp},      //
    {"hypot", MathFuncKind::Hypot},  //
    {"log", MathFuncKind::Log},      //
    {"max", MathFuncKind::Max},      //
    {"min", MathFuncKind::Min},      //
    {"mod", MathFuncKind::Mod},      //
    {"pow", MathFuncKind::Pow},      //
    {"rem", MathFuncKind::Rem},      //
    {"round", MathFuncKind::Round},  //
    {"sign", MathFuncKind::Sign},    //
    {"sin", MathFuncKind::Sin},      //
    {"sqrt", MathFuncKind::Sqrt},    //
    {"tan", MathFuncKind::Tan},      //
}};

DONNER_CONSTEXPR_MAP auto kMathFunctionMap = makeCompileTimeMap(kMathFunctions);

std::optional<MathFuncKind> LookupMathFunction(std::string_view name) {
  if (name.empty() || name.size() > 6) {
    return std::nullopt;
  }
  char lower[6];
  for (size_t i = 0; i < name.size(); ++i) {
    const char c = name[i];
    lower[i] = (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
  }
  if (const MathFuncKind* found = kMathFunctionMap.find(std::string_view(lower, name.size()))) {
    return *found;
  }
  return std::nullopt;
}

/// CSS Values 4 §10.9 dimensional exponent vector.
struct CssNumericType {
  int8_t length = 0;
  int8_t angle = 0;
  int8_t percent = 0;

  bool operator==(const CssNumericType& other) const = default;

  bool isNumber() const { return length == 0 && angle == 0 && percent == 0; }
  bool isLength() const { return length == 1 && angle == 0 && percent == 0; }
  bool isAngle() const { return length == 0 && angle == 1 && percent == 0; }
  bool isPercent() const { return length == 0 && angle == 0 && percent == 1; }

  static constexpr CssNumericType Number() { return {}; }
  static constexpr CssNumericType Length() { return {.length = 1}; }
  static constexpr CssNumericType Angle() { return {.angle = 1}; }
  static constexpr CssNumericType Percent() { return {.percent = 1}; }

  static std::optional<CssNumericType> Multiply(CssNumericType a, CssNumericType b) {
    const int l = static_cast<int>(a.length) + static_cast<int>(b.length);
    const int an = static_cast<int>(a.angle) + static_cast<int>(b.angle);
    const int p = static_cast<int>(a.percent) + static_cast<int>(b.percent);
    if (l < -64 || l > 64 || an < -64 || an > 64 || p < -64 || p > 64) {
      return std::nullopt;
    }
    return CssNumericType{static_cast<int8_t>(l), static_cast<int8_t>(an), static_cast<int8_t>(p)};
  }

  static std::optional<CssNumericType> Divide(CssNumericType a, CssNumericType b) {
    const int l = static_cast<int>(a.length) - static_cast<int>(b.length);
    const int an = static_cast<int>(a.angle) - static_cast<int>(b.angle);
    const int p = static_cast<int>(a.percent) - static_cast<int>(b.percent);
    if (l < -64 || l > 64 || an < -64 || an > 64 || p < -64 || p > 64) {
      return std::nullopt;
    }
    return CssNumericType{static_cast<int8_t>(l), static_cast<int8_t>(an), static_cast<int8_t>(p)};
  }
};

enum class PercentContext : uint8_t {
  Disallowed,
  Length,
  RawPercent,
};

ParseDiagnostic MathError(std::string_view reason, FileOffset offset) {
  return ParseDiagnostic::Error(RcString(reason), offset);
}

std::span<const css::ComponentValue> TrimWhitespace(
    std::span<const css::ComponentValue> components) {
  while (!components.empty() && components.front().isToken<Token::Whitespace>()) {
    components = components.subspan(1);
  }
  while (!components.empty() && components.back().isToken<Token::Whitespace>()) {
    components = components.subspan(0, components.size() - 1);
  }
  return components;
}

std::vector<std::span<const css::ComponentValue>> SplitCommaArguments(
    std::span<const css::ComponentValue> components) {
  std::vector<std::span<const css::ComponentValue>> args;
  size_t start = 0;
  for (size_t i = 0; i < components.size(); ++i) {
    if (components[i].isToken<Token::Comma>()) {
      args.push_back(components.subspan(start, i - start));
      start = i + 1;
    }
  }
  args.push_back(components.subspan(start));
  return args;
}

/// Converts an `<angle>` to degrees, its canonical unit (CSS Values 4, section 7.1).
std::optional<double> TryParseAngleDegrees(double value, const RcString& suffix) {
  if (suffix.equalsLowercase("deg")) {
    return value;
  }
  if (suffix.equalsLowercase("grad")) {
    return value * 0.9;
  }
  if (suffix.equalsLowercase("rad")) {
    return value * MathConstants<double>::kRadToDeg;
  }
  if (suffix.equalsLowercase("turn")) {
    return value * 360.0;
  }
  return std::nullopt;
}

class CssMathCompiler {
public:
  explicit CssMathCompiler(PercentContext percentContext) : percentContext_(percentContext) {}

  ParseResult<CssNumericType> compileRoot(const css::ComponentValue& component) {
    const auto* fn = std::get_if<css::Function>(&component.value);
    if (!fn) {
      return MathError("Expected CSS math function", component.sourceOffset());
    }
    return compileFunction(*fn);
  }

  std::vector<CssMathExpr::Instruction> takeInstructions() { return std::move(instructions_); }

private:
  std::optional<ParseDiagnostic> emit(CssMathExpr::Instruction inst, FileOffset offset) {
    if (nodeCount_ >= kMaxMathAstNodes) {
      return MathError("CSS math expression exceeds complexity limit", offset);
    }
    ++nodeCount_;
    instructions_.push_back(inst);
    return std::nullopt;
  }

  std::optional<ParseDiagnostic> emitPushNumber(double value, FileOffset offset,
                                                LengthUnit unit = LengthUnit::None) {
    CssMathExpr::Instruction inst;
    inst.op = CssMathOp::PushNumber;
    inst.unit = unit;
    inst.literal = value;
    return emit(inst, offset);
  }

  std::optional<ParseDiagnostic> emitPushCanonicalAngle(double degrees, FileOffset offset) {
    CssMathExpr::Instruction inst;
    inst.op = CssMathOp::PushCanonicalAngle;
    inst.literal = degrees;
    return emit(inst, offset);
  }

  std::optional<ParseDiagnostic> emitOp(CssMathOp op, FileOffset offset, uint16_t arity = 0,
                                        uint8_t flags = 0,
                                        CssRoundStrategy strategy = CssRoundStrategy::Nearest) {
    CssMathExpr::Instruction inst;
    inst.op = op;
    inst.arity = arity;
    inst.flags = flags;
    inst.roundStrategy = strategy;
    return emit(inst, offset);
  }

  ParseResult<CssNumericType> compileFunction(const css::Function& fn) {
    if (depth_ >= kMaxMathRecursionDepth) {
      return MathError("CSS math expression exceeds maximum nesting depth", fn.sourceOffset);
    }
    const auto maybeKind = LookupMathFunction(fn.name);
    if (!maybeKind) {
      return MathError("Unknown CSS math function", fn.sourceOffset);
    }

    ++depth_;
    auto result = compileFunctionBody(*maybeKind, fn.values, fn.sourceOffset);
    --depth_;
    return result;
  }

  static bool IsNoneIdent(std::span<const css::ComponentValue> span) {
    const auto trimmed = TrimWhitespace(span);
    if (trimmed.size() != 1) {
      return false;
    }
    const auto* ident = trimmed.front().tryGetToken<Token::Ident>();
    return ident != nullptr && ident->value.equalsLowercase("none");
  }

  static std::optional<CssRoundStrategy> ParseRoundStrategy(
      std::span<const css::ComponentValue> span) {
    const auto trimmed = TrimWhitespace(span);
    if (trimmed.size() != 1) {
      return std::nullopt;
    }
    const auto* ident = trimmed.front().tryGetToken<Token::Ident>();
    if (!ident) {
      return std::nullopt;
    }
    if (ident->value.equalsLowercase("nearest")) {
      return CssRoundStrategy::Nearest;
    }
    if (ident->value.equalsLowercase("up")) {
      return CssRoundStrategy::Up;
    }
    if (ident->value.equalsLowercase("down")) {
      return CssRoundStrategy::Down;
    }
    if (ident->value.equalsLowercase("to-zero")) {
      return CssRoundStrategy::ToZero;
    }
    return std::nullopt;
  }

  ParseResult<CssNumericType> compileVariadicSameType(std::span<const css::ComponentValue> body,
                                                      CssMathOp op, std::string_view name,
                                                      FileOffset offset) {
    const auto args = SplitCommaArguments(body);
    if (args.empty() || args.size() > std::numeric_limits<uint16_t>::max()) {
      return MathError("Invalid argument count in " + std::string(name), offset);
    }
    std::optional<CssNumericType> commonType;
    for (const auto arg : args) {
      auto t = compileCalcSum(arg, offset);
      if (t.hasError()) {
        return std::move(t.error());
      }
      if (!commonType) {
        commonType = t.result();
      } else if (*commonType != t.result()) {
        return MathError("Incompatible types in " + std::string(name), offset);
      }
    }
    if (auto err = emitOp(op, offset, static_cast<uint16_t>(args.size()))) {
      return std::move(*err);
    }
    return *commonType;
  }

  std::optional<ParseDiagnostic> compileOptionalClampBound(
      std::span<const css::ComponentValue> boundSpan, bool isNone,
      std::optional<CssNumericType> expectedType, std::string_view errMsg, FileOffset offset,
      std::optional<CssNumericType>& outType) {
    if (isNone) {
      return std::nullopt;
    }
    auto parsed = compileCalcSum(boundSpan, offset);
    if (parsed.hasError()) {
      return std::move(parsed.error());
    }
    if (expectedType && parsed.result() != *expectedType) {
      return MathError(std::string(errMsg), offset);
    }
    outType = parsed.result();
    return std::nullopt;
  }

  ParseResult<CssNumericType> compileClamp(std::span<const css::ComponentValue> body,
                                           FileOffset offset) {
    const auto args = SplitCommaArguments(body);
    if (args.size() != 3) {
      return MathError("clamp() requires exactly 3 arguments", offset);
    }
    const bool minIsNone = IsNoneIdent(args[0]);
    const bool maxIsNone = IsNoneIdent(args[2]);
    std::optional<CssNumericType> minType;
    if (auto err =
            compileOptionalClampBound(args[0], minIsNone, std::nullopt, "", offset, minType)) {
      return std::move(*err);
    }
    auto valType = compileCalcSum(args[1], offset);
    if (valType.hasError()) {
      return std::move(valType.error());
    }
    if (minType && *minType != valType.result()) {
      return MathError("Incompatible min bound type in clamp()", offset);
    }
    std::optional<CssNumericType> maxType;
    if (auto err =
            compileOptionalClampBound(args[2], maxIsNone, valType.result(),
                                      "Incompatible max bound type in clamp()", offset, maxType)) {
      return std::move(*err);
    }
    const uint8_t flags =
        (minIsNone ? CssMathExpr::kClampMinNone : 0) | (maxIsNone ? CssMathExpr::kClampMaxNone : 0);
    if (auto err = emitOp(CssMathOp::Clamp, offset, 0, flags)) {
      return std::move(*err);
    }
    return valType.result();
  }

  std::optional<ParseDiagnostic> compileRoundStep(
      std::span<const std::span<const css::ComponentValue>> valueArgs, CssNumericType aType,
      FileOffset offset) {
    if (valueArgs.size() == 1) {
      if (!aType.isNumber()) {
        return MathError("round() step B is required for non-number values", offset);
      }
      return emitPushNumber(1.0, offset);
    }
    auto bType = compileCalcSum(valueArgs[1], offset);
    if (bType.hasError()) {
      return std::move(bType.error());
    }
    if (bType.result() != aType) {
      return MathError("Incompatible types in round()", offset);
    }
    return std::nullopt;
  }

  ParseResult<CssNumericType> compileRound(std::span<const css::ComponentValue> body,
                                           FileOffset offset) {
    const auto args = SplitCommaArguments(body);
    if (args.empty() || args.size() > 3) {
      return MathError("Invalid argument count in round()", offset);
    }
    const auto parsedStrategy = ParseRoundStrategy(args[0]);
    const CssRoundStrategy strategy = parsedStrategy.value_or(CssRoundStrategy::Nearest);
    const std::span<const std::span<const css::ComponentValue>> valueArgs =
        std::span(args).subspan(parsedStrategy.has_value() ? 1 : 0);
    if (valueArgs.empty() || valueArgs.size() > 2) {
      return MathError("Invalid value arguments in round()", offset);
    }
    auto aType = compileCalcSum(valueArgs[0], offset);
    if (aType.hasError()) {
      return std::move(aType.error());
    }
    if (auto err = compileRoundStep(valueArgs, aType.result(), offset)) {
      return std::move(*err);
    }
    if (auto err = emitOp(CssMathOp::Round, offset, 0, 0, strategy)) {
      return std::move(*err);
    }
    return aType.result();
  }

  ParseResult<CssNumericType> compileBinarySameType(std::span<const css::ComponentValue> body,
                                                    CssMathOp op, CssNumericType returnOverride,
                                                    bool preserveType, std::string_view name,
                                                    FileOffset offset) {
    const auto args = SplitCommaArguments(body);
    if (args.size() != 2) {
      return MathError(std::string(name) + " requires exactly 2 arguments", offset);
    }
    auto aType = compileCalcSum(args[0], offset);
    if (aType.hasError()) {
      return std::move(aType.error());
    }
    auto bType = compileCalcSum(args[1], offset);
    if (bType.hasError()) {
      return std::move(bType.error());
    }
    if (aType.result() != bType.result()) {
      return MathError("Incompatible types in " + std::string(name), offset);
    }
    if (auto err = emitOp(op, offset)) {
      return std::move(*err);
    }
    return preserveType ? aType.result() : returnOverride;
  }

  ParseResult<CssNumericType> compileTrig(std::span<const css::ComponentValue> body, CssMathOp op,
                                          FileOffset offset) {
    const auto args = SplitCommaArguments(body);
    if (args.size() != 1) {
      return MathError("Trigonometric function requires exactly 1 argument", offset);
    }
    auto aType = compileCalcSum(args[0], offset);
    if (aType.hasError()) {
      return std::move(aType.error());
    }
    if (!aType.result().isNumber() && !aType.result().isAngle()) {
      return MathError("sin()/cos()/tan() requires a <number> or <angle>", offset);
    }
    const uint8_t flags = aType.result().isAngle() ? CssMathExpr::kAngleArgument : 0;
    if (auto err = emitOp(op, offset, /*arity=*/0, flags)) {
      return std::move(*err);
    }
    return CssNumericType::Number();
  }

  ParseResult<CssNumericType> compileUnaryNumber(std::span<const css::ComponentValue> body,
                                                 CssMathOp op, CssNumericType returnType,
                                                 std::string_view name, FileOffset offset) {
    const auto args = SplitCommaArguments(body);
    if (args.size() != 1) {
      return MathError(std::string(name) + " requires exactly 1 argument", offset);
    }
    auto aType = compileCalcSum(args[0], offset);
    if (aType.hasError()) {
      return std::move(aType.error());
    }
    if (!aType.result().isNumber()) {
      return MathError(std::string(name) + " requires a <number> argument", offset);
    }
    if (auto err = emitOp(op, offset)) {
      return std::move(*err);
    }
    return returnType;
  }

  ParseResult<CssNumericType> compilePow(std::span<const css::ComponentValue> body,
                                         FileOffset offset) {
    const auto args = SplitCommaArguments(body);
    if (args.size() != 2) {
      return MathError("pow() requires exactly 2 arguments", offset);
    }
    auto xType = compileCalcSum(args[0], offset);
    if (xType.hasError()) {
      return std::move(xType.error());
    }
    auto yType = compileCalcSum(args[1], offset);
    if (yType.hasError()) {
      return std::move(yType.error());
    }
    if (!xType.result().isNumber() || !yType.result().isNumber()) {
      return MathError("pow() requires <number> arguments", offset);
    }
    if (auto err = emitOp(CssMathOp::Pow, offset)) {
      return std::move(*err);
    }
    return CssNumericType::Number();
  }

  ParseResult<CssNumericType> compileLog(std::span<const css::ComponentValue> body,
                                         FileOffset offset) {
    const auto args = SplitCommaArguments(body);
    if (args.empty() || args.size() > 2) {
      return MathError("log() requires 1 or 2 arguments", offset);
    }
    auto aType = compileCalcSum(args[0], offset);
    if (aType.hasError()) {
      return std::move(aType.error());
    }
    if (!aType.result().isNumber()) {
      return MathError("log() requires <number> arguments", offset);
    }
    if (args.size() == 2) {
      auto bType = compileCalcSum(args[1], offset);
      if (bType.hasError()) {
        return std::move(bType.error());
      }
      if (!bType.result().isNumber()) {
        return MathError("log() base must be a <number>", offset);
      }
      if (auto err = emitOp(CssMathOp::LogBase, offset)) {
        return std::move(*err);
      }
      return CssNumericType::Number();
    }
    if (auto err = emitOp(CssMathOp::Log, offset)) {
      return std::move(*err);
    }
    return CssNumericType::Number();
  }

  ParseResult<CssNumericType> compileUnaryAny(std::span<const css::ComponentValue> body,
                                              CssMathOp op, bool preserveType,
                                              std::string_view name, FileOffset offset) {
    const auto args = SplitCommaArguments(body);
    if (args.size() != 1) {
      return MathError(std::string(name) + " requires exactly 1 argument", offset);
    }
    auto aType = compileCalcSum(args[0], offset);
    if (aType.hasError()) {
      return std::move(aType.error());
    }
    if (auto err = emitOp(op, offset)) {
      return std::move(*err);
    }
    return preserveType ? aType.result() : CssNumericType::Number();
  }

  ParseResult<CssNumericType> compileBasicOrSteppedFunction(
      MathFuncKind kind, std::span<const css::ComponentValue> body, FileOffset offset) {
    switch (kind) {
      case MathFuncKind::Calc: return compileCalcSum(body, offset);
      case MathFuncKind::Min:
        return compileVariadicSameType(body, CssMathOp::Min, "min()/max()", offset);
      case MathFuncKind::Max:
        return compileVariadicSameType(body, CssMathOp::Max, "min()/max()", offset);
      case MathFuncKind::Clamp: return compileClamp(body, offset);
      case MathFuncKind::Round: return compileRound(body, offset);
      case MathFuncKind::Mod:
        return compileBinarySameType(body, CssMathOp::Mod, CssNumericType::Number(), true,
                                     "mod()/rem()", offset);
      case MathFuncKind::Rem:
        return compileBinarySameType(body, CssMathOp::Rem, CssNumericType::Number(), true,
                                     "mod()/rem()", offset);
      default: UTILS_UNREACHABLE();
    }
  }

  ParseResult<CssNumericType> compileTrigFunction(MathFuncKind kind,
                                                  std::span<const css::ComponentValue> body,
                                                  FileOffset offset) {
    switch (kind) {
      case MathFuncKind::Sin: return compileTrig(body, CssMathOp::Sin, offset);
      case MathFuncKind::Cos: return compileTrig(body, CssMathOp::Cos, offset);
      case MathFuncKind::Tan: return compileTrig(body, CssMathOp::Tan, offset);
      case MathFuncKind::Asin:
        return compileUnaryNumber(body, CssMathOp::Asin, CssNumericType::Angle(),
                                  "asin()/acos()/atan()", offset);
      case MathFuncKind::Acos:
        return compileUnaryNumber(body, CssMathOp::Acos, CssNumericType::Angle(),
                                  "asin()/acos()/atan()", offset);
      case MathFuncKind::Atan:
        return compileUnaryNumber(body, CssMathOp::Atan, CssNumericType::Angle(),
                                  "asin()/acos()/atan()", offset);
      case MathFuncKind::Atan2:
        return compileBinarySameType(body, CssMathOp::Atan2, CssNumericType::Angle(), false,
                                     "atan2()", offset);
      default: UTILS_UNREACHABLE();
    }
  }

  ParseResult<CssNumericType> compileExpOrSignFunction(MathFuncKind kind,
                                                       std::span<const css::ComponentValue> body,
                                                       FileOffset offset) {
    switch (kind) {
      case MathFuncKind::Pow: return compilePow(body, offset);
      case MathFuncKind::Sqrt:
        return compileUnaryNumber(body, CssMathOp::Sqrt, CssNumericType::Number(), "sqrt()/exp()",
                                  offset);
      case MathFuncKind::Hypot:
        return compileVariadicSameType(body, CssMathOp::Hypot, "hypot()", offset);
      case MathFuncKind::Log: return compileLog(body, offset);
      case MathFuncKind::Exp:
        return compileUnaryNumber(body, CssMathOp::Exp, CssNumericType::Number(), "sqrt()/exp()",
                                  offset);
      case MathFuncKind::Abs: return compileUnaryAny(body, CssMathOp::Abs, true, "abs()", offset);
      case MathFuncKind::Sign:
        return compileUnaryAny(body, CssMathOp::Sign, false, "sign()", offset);
      default: UTILS_UNREACHABLE();
    }
  }

  ParseResult<CssNumericType> compileFunctionBody(MathFuncKind kind,
                                                  std::span<const css::ComponentValue> body,
                                                  FileOffset offset) {
    if (kind <= MathFuncKind::Rem) {
      return compileBasicOrSteppedFunction(kind, body, offset);
    }
    if (kind <= MathFuncKind::Atan2) {
      return compileTrigFunction(kind, body, offset);
    }
    return compileExpOrSignFunction(kind, body, offset);
  }

  static void SkipWhitespaceTokens(std::span<const css::ComponentValue> span, size_t& pos) {
    while (pos < span.size() && span[pos].isToken<Token::Whitespace>()) {
      ++pos;
    }
  }

  ParseResult<char> consumeSumOperator(std::span<const css::ComponentValue> span, size_t& pos,
                                       bool hadLeadingWs, FileOffset& opOffset) {
    const auto* delim = span[pos].tryGetToken<Token::Delim>();
    if (!delim || (delim->value != '+' && delim->value != '-')) {
      return MathError("Unexpected token in CSS math sum", span[pos].sourceOffset());
    }
    opOffset = span[pos].sourceOffset();
    const char opChar = delim->value;
    if (!hadLeadingWs) {
      return MathError("CSS math '+' and '-' operators require surrounding whitespace", opOffset);
    }
    ++pos;
    const size_t afterOp = pos;
    SkipWhitespaceTokens(span, pos);
    if (pos == afterOp || pos >= span.size()) {
      return MathError("CSS math '+' and '-' operators require surrounding whitespace", opOffset);
    }
    return opChar;
  }

  ParseResult<CssNumericType> compileCalcSum(std::span<const css::ComponentValue> span,
                                             FileOffset fallbackOffset) {
    size_t pos = 0;
    SkipWhitespaceTokens(span, pos);
    if (pos >= span.size()) {
      return MathError("Empty CSS math expression", fallbackOffset);
    }

    auto lhs = compileCalcProduct(span, pos, fallbackOffset);
    if (lhs.hasError()) {
      return std::move(lhs.error());
    }
    const CssNumericType resultType = lhs.result();

    while (pos < span.size()) {
      const size_t wsStart = pos;
      SkipWhitespaceTokens(span, pos);
      if (pos >= span.size()) {
        break;
      }
      FileOffset opOffset = fallbackOffset;
      auto opChar = consumeSumOperator(span, pos, pos > wsStart, opOffset);
      if (opChar.hasError()) {
        return std::move(opChar.error());
      }
      auto rhs = compileCalcProduct(span, pos, opOffset);
      if (rhs.hasError()) {
        return std::move(rhs.error());
      }
      if (rhs.result() != resultType) {
        return MathError("Incompatible types in CSS math addition/subtraction", opOffset);
      }
      if (auto err = emitOp(opChar.result() == '+' ? CssMathOp::Add : CssMathOp::Sub, opOffset)) {
        return std::move(*err);
      }
    }

    return resultType;
  }

  std::optional<std::pair<char, FileOffset>> tryConsumeProductOperator(
      std::span<const css::ComponentValue> span, size_t& pos) {
    const size_t savedPos = pos;
    SkipWhitespaceTokens(span, pos);
    if (pos >= span.size()) {
      pos = savedPos;
      return std::nullopt;
    }
    const auto* delim = span[pos].tryGetToken<Token::Delim>();
    if (!delim || (delim->value != '*' && delim->value != '/')) {
      pos = savedPos;
      return std::nullopt;
    }
    const std::pair<char, FileOffset> op{delim->value, span[pos].sourceOffset()};
    ++pos;
    SkipWhitespaceTokens(span, pos);
    return op;
  }

  ParseResult<CssNumericType> compileCalcProduct(std::span<const css::ComponentValue> span,
                                                 size_t& pos, FileOffset fallbackOffset) {
    auto lhs = compileCalcValue(span, pos, fallbackOffset);
    if (lhs.hasError()) {
      return std::move(lhs.error());
    }
    CssNumericType resultType = lhs.result();

    while (auto op = tryConsumeProductOperator(span, pos)) {
      const auto [opChar, opOffset] = *op;
      if (pos >= span.size()) {
        return MathError("Expected operand after '*' or '/' in CSS math expression", opOffset);
      }
      auto rhs = compileCalcValue(span, pos, opOffset);
      if (rhs.hasError()) {
        return std::move(rhs.error());
      }
      const std::optional<CssNumericType> combined =
          opChar == '*' ? CssNumericType::Multiply(resultType, rhs.result())
                        : CssNumericType::Divide(resultType, rhs.result());
      if (!combined) {
        return MathError("Dimension exponent overflow in CSS math expression", opOffset);
      }
      resultType = *combined;
      if (auto err = emitOp(opChar == '*' ? CssMathOp::Mul : CssMathOp::Div, opOffset)) {
        return std::move(*err);
      }
    }

    return resultType;
  }

  ParseResult<CssNumericType> compilePercentageToken(const Token::Percentage& pct,
                                                     FileOffset offset) {
    if (percentContext_ == PercentContext::Disallowed) {
      return MathError("Percentages are not allowed in this CSS math expression", offset);
    }
    if (percentContext_ == PercentContext::Length) {
      CssMathExpr::Instruction inst;
      inst.op = CssMathOp::PushPercentLength;
      inst.literal = pct.value;
      if (auto err = emit(inst, offset)) {
        return std::move(*err);
      }
      return CssNumericType::Length();
    }
    if (auto err = emitPushNumber(pct.value, offset)) {
      return std::move(*err);
    }
    return CssNumericType::Percent();
  }

  ParseResult<CssNumericType> compileDimensionToken(const Token::Dimension& dim,
                                                    FileOffset offset) {
    if (dim.suffixUnit.has_value()) {
      const LengthUnit unit = *dim.suffixUnit;
      if (IsAbsoluteLengthUnit(unit)) {
        const double px = ResolveLengthUnitToPixels(dim.value, unit, Box2d::CreateEmpty(Vector2d()),
                                                    FontMetrics(), LengthExtent::Mixed);
        if (auto err = emitPushNumber(px, offset, LengthUnit::Px)) {
          return std::move(*err);
        }
        return CssNumericType::Length();
      }
      CssMathExpr::Instruction inst;
      inst.op = CssMathOp::PushRelativeLength;
      inst.unit = unit;
      inst.literal = dim.value;
      if (auto err = emit(inst, offset)) {
        return std::move(*err);
      }
      return CssNumericType::Length();
    }
    if (const auto maybeDegrees = TryParseAngleDegrees(dim.value, dim.suffixString)) {
      if (auto err = emitPushCanonicalAngle(*maybeDegrees, offset)) {
        return std::move(*err);
      }
      return CssNumericType::Angle();
    }
    return MathError("Unsupported unit in CSS math expression", offset);
  }

  static std::optional<double> LookupMathConstant(const RcString& name) {
    if (name.equalsLowercase("e")) {
      return std::numbers::e;
    }
    if (name.equalsLowercase("pi")) {
      return std::numbers::pi;
    }
    if (name.equalsLowercase("infinity")) {
      return std::numeric_limits<double>::infinity();
    }
    if (name.equalsLowercase("-infinity")) {
      return -std::numeric_limits<double>::infinity();
    }
    if (name.equalsLowercase("nan")) {
      return std::numeric_limits<double>::quiet_NaN();
    }
    return std::nullopt;
  }

  ParseResult<CssNumericType> compileParenthesizedBlock(const css::SimpleBlock& block,
                                                        FileOffset offset) {
    if (block.associatedToken != Token::indexOf<Token::Parenthesis>()) {
      return MathError("Unexpected block in CSS math expression", offset);
    }
    if (depth_ >= kMaxMathRecursionDepth) {
      return MathError("CSS math expression exceeds maximum nesting depth", offset);
    }
    ++depth_;
    auto inner = compileCalcSum(block.values, offset);
    --depth_;
    return inner;
  }

  ParseResult<CssNumericType> compileCalcValue(std::span<const css::ComponentValue> span,
                                               size_t& pos, FileOffset fallbackOffset) {
    if (pos >= span.size()) {
      return MathError("Expected operand in CSS math expression", fallbackOffset);
    }
    const css::ComponentValue& cv = span[pos];
    const FileOffset offset = cv.sourceOffset();

    if (const auto* number = cv.tryGetToken<Token::Number>()) {
      ++pos;
      if (auto err = emitPushNumber(number->value, offset)) {
        return std::move(*err);
      }
      return CssNumericType::Number();
    }
    if (const auto* pct = cv.tryGetToken<Token::Percentage>()) {
      ++pos;
      return compilePercentageToken(*pct, offset);
    }
    if (const auto* dim = cv.tryGetToken<Token::Dimension>()) {
      ++pos;
      return compileDimensionToken(*dim, offset);
    }
    if (const auto* ident = cv.tryGetToken<Token::Ident>()) {
      ++pos;
      if (const auto constant = LookupMathConstant(ident->value)) {
        if (auto err = emitPushNumber(*constant, offset)) {
          return std::move(*err);
        }
        return CssNumericType::Number();
      }
      return MathError("Unknown identifier in CSS math expression", offset);
    }
    if (const auto* block = std::get_if<css::SimpleBlock>(&cv.value)) {
      ++pos;
      return compileParenthesizedBlock(*block, offset);
    }

    if (const auto* fn = std::get_if<css::Function>(&cv.value)) {
      ++pos;
      return compileFunction(*fn);
    }

    return MathError("Unexpected token in CSS math expression", offset);
  }

  PercentContext percentContext_;
  std::vector<CssMathExpr::Instruction> instructions_;
  size_t nodeCount_ = 0;
  size_t depth_ = 0;
};

ParseResult<CssMathScalar> ParseMathAngle(const css::ComponentValue& component,
                                          double unitsPerDegree, double minClamp, double maxClamp) {
  CssMathCompiler compiler(PercentContext::Disallowed);
  auto typeResult = compiler.compileRoot(component);
  if (typeResult.hasError()) {
    return std::move(typeResult.error());
  }
  if (!typeResult.result().isAngle()) {
    return MathError("CSS math expression does not resolve to an angle", component.sourceOffset());
  }

  std::vector<CssMathExpr::Instruction> instructions = compiler.takeInstructions();
  if (unitsPerDegree != 1.0) {
    CssMathExpr::Instruction pushScale;
    pushScale.op = CssMathOp::PushNumber;
    pushScale.literal = unitsPerDegree;
    instructions.push_back(pushScale);

    CssMathExpr::Instruction mul;
    mul.op = CssMathOp::Mul;
    instructions.push_back(mul);
  }

  CssMathExprPtr expr = CssMathExpr::Create(std::move(instructions), minClamp, maxClamp);
  if (expr->isConstant()) {
    return CssMathScalar(expr->evaluateConstant(), false);
  }
  return CssMathScalar::FromExpr(std::move(expr), false);
}

}  // namespace

bool IsMathFunctionName(std::string_view name) {
  return LookupMathFunction(name).has_value();
}

bool IsMathFunction(const css::ComponentValue& component) {
  const auto* fn = std::get_if<css::Function>(&component.value);
  return fn != nullptr && IsMathFunctionName(fn->name);
}

ParseResult<Lengthd> ParseMathLength(const css::ComponentValue& component, bool allowPercentage,
                                     bool allowNumber, double minClamp, double maxClamp) {
  CssMathCompiler compiler(allowPercentage ? PercentContext::Length : PercentContext::Disallowed);
  auto typeResult = compiler.compileRoot(component);
  if (typeResult.hasError()) {
    return std::move(typeResult.error());
  }

  const CssNumericType type = typeResult.result();
  const bool validType = type.isLength() || (allowNumber && type.isNumber());
  if (!validType) {
    return MathError("CSS math expression does not resolve to a length", component.sourceOffset());
  }

  CssMathExprPtr expr = CssMathExpr::Create(compiler.takeInstructions(), minClamp, maxClamp);
  if (expr->isConstant()) {
    const LengthUnit unit = type.isNumber() ? LengthUnit::None : LengthUnit::Px;
    return Lengthd(expr->evaluateConstant(), unit);
  }
  return Lengthd::FromMathExpr(std::move(expr));
}

ParseResult<CssMathScalar> ParseMathNumber(const css::ComponentValue& component, double minClamp,
                                           double maxClamp) {
  CssMathCompiler compiler(PercentContext::Disallowed);
  auto typeResult = compiler.compileRoot(component);
  if (typeResult.hasError()) {
    return std::move(typeResult.error());
  }
  if (!typeResult.result().isNumber()) {
    return MathError("CSS math expression does not resolve to a number", component.sourceOffset());
  }

  CssMathExprPtr expr = CssMathExpr::Create(compiler.takeInstructions(), minClamp, maxClamp);
  if (expr->isConstant()) {
    return CssMathScalar(expr->evaluateConstant(), false);
  }
  return CssMathScalar::FromExpr(std::move(expr), false);
}

ParseResult<CssMathScalar> ParseMathNumberOrPercentage(const css::ComponentValue& component,
                                                       bool scalePercentZeroToOne, double minClamp,
                                                       double maxClamp) {
  CssMathCompiler compiler(PercentContext::RawPercent);
  auto typeResult = compiler.compileRoot(component);
  if (typeResult.hasError()) {
    return std::move(typeResult.error());
  }
  const CssNumericType type = typeResult.result();
  if (!type.isNumber() && !type.isPercent()) {
    return MathError("CSS math expression does not resolve to a number or percentage",
                     component.sourceOffset());
  }

  std::vector<CssMathExpr::Instruction> instructions = compiler.takeInstructions();
  if (type.isPercent() && scalePercentZeroToOne) {
    CssMathExpr::Instruction pushScale;
    pushScale.op = CssMathOp::PushNumber;
    pushScale.literal = 0.01;
    instructions.push_back(pushScale);

    CssMathExpr::Instruction mul;
    mul.op = CssMathOp::Mul;
    instructions.push_back(mul);
  }

  CssMathExprPtr expr = CssMathExpr::Create(std::move(instructions), minClamp, maxClamp);
  if (expr->isConstant()) {
    return CssMathScalar(expr->evaluateConstant(), type.isPercent());
  }
  return CssMathScalar::FromExpr(std::move(expr), type.isPercent());
}

ParseResult<CssMathScalar> ParseMathAngleDegrees(const css::ComponentValue& component,
                                                 double minClamp, double maxClamp) {
  return ParseMathAngle(component, 1.0, minClamp, maxClamp);
}

ParseResult<CssMathScalar> ParseMathAngleRadians(const css::ComponentValue& component,
                                                 double minClamp, double maxClamp) {
  return ParseMathAngle(component, MathConstants<double>::kDegToRad, minClamp, maxClamp);
}

ParseResult<int> ParseMathInteger(const css::ComponentValue& component, int minClamp,
                                  int maxClamp) {
  auto numberResult =
      ParseMathNumber(component, static_cast<double>(minClamp), static_cast<double>(maxClamp));
  if (numberResult.hasError()) {
    return std::move(numberResult.error());
  }
  if (!numberResult.result().isConstant()) {
    return MathError("CSS math integer cannot depend on layout-relative units",
                     component.sourceOffset());
  }
  // CSS Values 4 #combine-integers: round to nearest integer, half toward +infinity.
  const double rounded = std::floor(numberResult.result().constantValue + 0.5);
  return static_cast<int>(
      std::clamp(rounded, static_cast<double>(minClamp), static_cast<double>(maxClamp)));
}

}  // namespace donner::css::parser
