#pragma once
/// @file

#include <atomic>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <vector>

#include "donner/base/Box.h"
#include "donner/base/MathUtils.h"
#include "donner/base/RcString.h"
#include "donner/base/RelativeLengthMetrics.h"
#include "donner/base/Utils.h"

namespace donner {

/// Rounding strategy for the CSS Values 4 `round()` math function.
enum class CssRoundStrategy : uint8_t {
  Nearest,  ///< Round to nearest multiple of B, ties toward +infinity.
  Up,       ///< Round toward +infinity.
  Down,     ///< Round toward -infinity.
  ToZero,   ///< Round toward 0.
};

/// Postfix bytecode opcodes for deferred CSS Values 4 mathematical expressions.
enum class CssMathOp : uint8_t {
  PushNumber,          ///< Push literal double (numbers, constants, or canonical px when unit==Px).
  PushCanonicalAngle,  ///< Push literal angle in degrees, the canonical unit.
  PushPercentLength,   ///< Push percentage resolved against viewBox and LengthExtent.
  PushRelativeLength,  ///< Push relative length resolved via FontMetrics and viewBox.
  Add,                 ///< Pop b, a; push a + b.
  Sub,                 ///< Pop b, a; push a - b.
  Mul,                 ///< Pop b, a; push a * b.
  Div,                 ///< Pop b, a; push a / b.
  Neg,                 ///< Pop a; push -a.
  Min,                 ///< Pop `arity` operands; push minimum (NaN propagates).
  Max,                 ///< Pop `arity` operands; push maximum (NaN propagates).
  Clamp,               ///< Pop operands per `flags` (`kClampMinNone`, `kClampMaxNone`); push clamp.
  Round,               ///< Pop B, A; push CSS round(strategy, A, B).
  Mod,                 ///< Pop B, A; push CSS mod(A, B) (sign of divisor B).
  Rem,                 ///< Pop B, A; push CSS rem(A, B) (sign of dividend A).
  Sin,                 ///< Pop a (radians, or degrees with `kAngleArgument`); push sin(a).
  Cos,                 ///< Pop a (radians, or degrees with `kAngleArgument`); push cos(a).
  Tan,                 ///< Pop a (radians, or degrees with `kAngleArgument`); push tan(a).
  Asin,                ///< Pop a; push asin(a) in degrees.
  Acos,                ///< Pop a; push acos(a) in degrees.
  Atan,                ///< Pop a; push atan(a) in degrees.
  Atan2,               ///< Pop x, y; push atan2(y, x) in degrees.
  Pow,                 ///< Pop y, x; push pow(x, y).
  Sqrt,                ///< Pop a; push sqrt(a).
  Hypot,               ///< Pop `arity` operands; push Euclidean norm.
  Log,                 ///< Pop a; push ln(a).
  LogBase,             ///< Pop base, a; push log_base(a).
  Exp,                 ///< Pop a; push exp(a).
  Abs,                 ///< Pop a; push fabs(a).
  Sign,                ///< Pop a; push CSS sign(a) (-1, -0, +0, +1, or NaN).
};

class CssMathExpr;

/**
 * Compact 8-byte intrusive reference-counted pointer to an immutable \ref CssMathExpr.
 *
 * Keeps `Length<double>` at 24 bytes and outlines atomic reference-count operations behind a cold
 * non-null branch so non-math lengths incur zero heap traffic and minimal inline codegen.
 */
class CssMathExprPtr {
public:
  /// Constructs a null pointer.
  constexpr CssMathExprPtr() noexcept = default;
  /// Constructs a null pointer.
  constexpr CssMathExprPtr(std::nullptr_t) noexcept {}

  /// Adopts an existing reference (does not increment refcount).
  static CssMathExprPtr Adopt(const CssMathExpr* expr) noexcept {
    CssMathExprPtr ptr;
    ptr.ptr_ = expr;
    return ptr;
  }

  /// Copy constructor; retains only when non-null.
  CssMathExprPtr(const CssMathExprPtr& other) noexcept : ptr_(other.ptr_) {
    if (UTILS_PREDICT_FALSE(ptr_ != nullptr)) {
      Retain(ptr_);
    }
  }

  /// Move constructor.
  CssMathExprPtr(CssMathExprPtr&& other) noexcept : ptr_(other.ptr_) { other.ptr_ = nullptr; }

  /// Destructor; releases only when non-null.
  ~CssMathExprPtr() noexcept {
    if (UTILS_PREDICT_FALSE(ptr_ != nullptr)) {
      Release(ptr_);
    }
  }

  /// Copy assignment.
  CssMathExprPtr& operator=(const CssMathExprPtr& other) noexcept {
    if (this != &other) {
      const CssMathExpr* old = ptr_;
      ptr_ = other.ptr_;
      if (UTILS_PREDICT_FALSE(ptr_ != nullptr)) {
        Retain(ptr_);
      }
      if (UTILS_PREDICT_FALSE(old != nullptr)) {
        Release(old);
      }
    }
    return *this;
  }

  /// Move assignment.
  CssMathExprPtr& operator=(CssMathExprPtr&& other) noexcept {
    if (this != &other) {
      const CssMathExpr* old = ptr_;
      ptr_ = other.ptr_;
      other.ptr_ = nullptr;
      if (UTILS_PREDICT_FALSE(old != nullptr)) {
        Release(old);
      }
    }
    return *this;
  }

  /// Returns the raw pointer, or nullptr.
  const CssMathExpr* get() const noexcept { return ptr_; }
  /// Dereferences the stored expression.
  const CssMathExpr& operator*() const noexcept { return *ptr_; }
  /// Member access for the stored expression.
  const CssMathExpr* operator->() const noexcept { return ptr_; }
  /// Returns true when pointing to an expression.
  explicit operator bool() const noexcept { return ptr_ != nullptr; }

private:
  UTILS_NOINLINE static void Retain(const CssMathExpr* expr) noexcept;
  UTILS_NOINLINE static void Release(const CssMathExpr* expr) noexcept;

  const CssMathExpr* ptr_ = nullptr;
};

/**
 * Immutable compiled CSS Values 4 mathematical expression evaluated iteratively over an RPN stack.
 */
class CssMathExpr {
public:
  /// Clamp flag: minimum bound is `none`.
  static constexpr uint8_t kClampMinNone = 1u << 0;
  /// Clamp flag: maximum bound is `none`.
  static constexpr uint8_t kClampMaxNone = 1u << 1;
  /// Sin/Cos/Tan flag: the operand is an `<angle>` in degrees, not a `<number>` in radians.
  static constexpr uint8_t kAngleArgument = 1u << 0;

  /// A single postfix instruction.
  struct Instruction {
    CssMathOp op = CssMathOp::PushNumber;                        ///< Opcode.
    LengthUnit unit = LengthUnit::None;                          ///< Unit for PushRelativeLength.
    CssRoundStrategy roundStrategy = CssRoundStrategy::Nearest;  ///< Strategy for Round.
    uint8_t flags = 0;     ///< Flags for Clamp and Sin/Cos/Tan.
    uint16_t arity = 0;    ///< Operand count for Min/Max/Hypot.
    double literal = 0.0;  ///< Numeric literal for Push* ops.

    /// Exact structural equality.
    bool operator==(const Instruction& other) const;
    /// Total ordering for deterministic comparison and caching.
    std::partial_ordering operator<=>(const Instruction& other) const;
  };

  /**
   * Create a new reference-counted \ref CssMathExpr from compiled postfix instructions.
   *
   * @param instructions Non-empty postfix bytecode sequence.
   * @param minClamp Top-level minimum clamp bound (default -infinity).
   * @param maxClamp Top-level maximum clamp bound (default +infinity).
   * @return Owning intrusive pointer to the immutable expression.
   */
  static CssMathExprPtr Create(std::vector<Instruction> instructions,
                               double minClamp = -std::numeric_limits<double>::infinity(),
                               double maxClamp = std::numeric_limits<double>::infinity());

  /// Evaluates the expression with CSS Values 4 IEEE-754 semantics and top-level clamping.
  double evaluate(const Box2d& viewBox, const FontMetrics& fontMetrics,
                  LengthExtent extent = LengthExtent::Mixed) const;

  /// Evaluates a context-free expression with empty viewBox and default metrics.
  double evaluateConstant() const;

  /**
   * Returns a copy of this expression with top-level clamp bounds tightened to
   * `[std::max(minClamp_, minVal), std::min(maxClamp_, maxVal)]`.
   */
  CssMathExprPtr withClamp(double minVal, double maxVal) const;

  /**
   * Freeze declaring-element units (`em`, `rem`, and optionally `%` and `lh`) into literal px
   * constants for inherited properties (`font-size`, `line-height`, `text-indent`, `inset`,
   * `text-decoration-thickness`).
   *
   * @param emPx Declaring element's font-size in pixels (for `em`).
   * @param remPx Root element's font-size in pixels (for `rem`).
   * @param percentBasePx Optional percentage basis in pixels (e.g. font-size for `line-height`).
   * @param parentLhPx Optional parent line-height in pixels (for `lh` in
   * `font-size`/`line-height`).
   * @return A newly bound expression, which may become context-free (`isConstant()`).
   */
  CssMathExprPtr bindDeclaringLengths(double emPx, double remPx,
                                      std::optional<double> percentBasePx = std::nullopt,
                                      std::optional<double> parentLhPx = std::nullopt) const;
  /// Prevent accidental `bool -> double` conversion for `remPx`.
  CssMathExprPtr bindDeclaringLengths(double, bool, std::optional<double> = std::nullopt,
                                      std::optional<double> = std::nullopt) const = delete;

  /// True if evaluation depends on no percentages or relative length units.
  bool isConstant() const { return !usesPercentage_ && !usesRelativeLength_; }
  /// True if any instruction references a `%` length.
  bool usesPercentage() const { return usesPercentage_; }
  /// True if any instruction references a relative length unit.
  bool usesRelativeLength() const { return usesRelativeLength_; }
  /// True if any instruction references a viewport unit (`vw`, `vh`, `vi`, `vb`, `sv*`, etc.).
  bool usesViewportUnit() const { return usesViewportUnit_; }
  /// True if any instruction references a font-metric or line-height unit (`ex`, `cap`, `ch`, `ic`,
  /// `lh`, `r*`).
  bool usesFontMetricUnit() const { return usesFontMetricUnit_; }

  /// Top-level minimum clamp bound.
  double minClamp() const { return minClamp_; }
  /// Top-level maximum clamp bound.
  double maxClamp() const { return maxClamp_; }
  /// Read-only view of the compiled postfix instructions.
  std::span<const Instruction> instructions() const { return instructions_; }

  /// Approximate heap bytes owned by this expression (for resource budgets).
  size_t allocatedBytes() const {
    return sizeof(CssMathExpr) + instructions_.capacity() * sizeof(Instruction);
  }

  /// Human-readable CSS-like diagnostic string (does not use `<sstream>`).
  RcString toCssText() const;

  /// Structural equality.
  bool operator==(const CssMathExpr& other) const;
  /// Structural ordering.
  std::partial_ordering operator<=>(const CssMathExpr& other) const;

private:
  friend class CssMathExprPtr;

  CssMathExpr(std::vector<Instruction> instructions, double minClamp, double maxClamp);

  mutable std::atomic<uint32_t> refCount_{1};
  std::vector<Instruction> instructions_;
  double minClamp_ = -std::numeric_limits<double>::infinity();
  double maxClamp_ = std::numeric_limits<double>::infinity();
  bool usesPercentage_ = false;
  bool usesRelativeLength_ = false;
  bool usesViewportUnit_ = false;
  bool usesFontMetricUnit_ = false;
};

/**
 * A parsed CSS numeric, percentage, or angle value that is either a constant scalar or a deferred
 * context-dependent \ref CssMathExpr (for example, `calc(1lh / 24px)` in `scale()`).
 */
struct CssMathScalar {
  /// Constant scalar value when \ref expr is null.
  double constantValue = 0.0;
  /// Non-null when evaluation depends on `FontMetrics` or percentage extents.
  CssMathExprPtr expr;
  /// True if the resolved CSS type was `<percentage>`.
  bool isPercentage = false;

  /// Default constructor (0.0 constant).
  CssMathScalar() = default;

  /// Construct a constant scalar value.
  explicit CssMathScalar(double value, bool isPercentage = false)
      : constantValue(value), isPercentage(isPercentage) {}

  /// Construct a deferred scalar backed by \p expr.
  static CssMathScalar FromExpr(CssMathExprPtr expr, bool isPercentage = false) {
    CssMathScalar result;
    result.expr = std::move(expr);
    result.isPercentage = isPercentage;
    return result;
  }

  /// Returns true if this scalar is already resolved to a constant.
  bool isConstant() const { return !expr; }

  /// Evaluates the scalar using \p viewBox, \p fontMetrics, and \p extent.
  double evaluate(const Box2d& viewBox, const FontMetrics& fontMetrics,
                  LengthExtent extent = LengthExtent::Mixed) const {
    if (UTILS_PREDICT_FALSE(static_cast<bool>(expr))) {
      return expr->evaluate(viewBox, fontMetrics, extent);
    }
    return constantValue;
  }

  /// Structural equality.
  bool operator==(const CssMathScalar& other) const {
    if (isPercentage != other.isPercentage) {
      return false;
    }
    if (expr || other.expr) {
      return expr && other.expr && *expr == *other.expr;
    }
    return NearEquals(constantValue, other.constantValue);
  }

  /// Structural ordering.
  std::partial_ordering operator<=>(const CssMathScalar& other) const {
    if (auto cmp = isPercentage <=> other.isPercentage; cmp != 0) {
      return cmp;
    }
    const bool hasA = static_cast<bool>(expr);
    const bool hasB = static_cast<bool>(other.expr);
    if (hasA != hasB) {
      return hasA <=> hasB;
    }
    if (hasA) {
      return *expr <=> *other.expr;
    }
    if (NearEquals(constantValue, other.constantValue)) {
      return std::partial_ordering::equivalent;
    }
    return constantValue <=> other.constantValue;
  }
};

}  // namespace donner
