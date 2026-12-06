#pragma once
/// @file

#include <algorithm>
#include <array>
#include <cmath>
#include <utility>
#include <variant>
#include <vector>

#include "donner/base/CssMathExpr.h"
#include "donner/base/Length.h"
#include "donner/base/Transform.h"

namespace donner::svg {

/**
 * Compared to an SVG transform, CSS transforms have additional features, such as the ability to add
 * units to the `translate()` function (`translate(1em, 30px)`) or CSS Values 4 math expressions
 * referencing relative units (`scale(calc(1lh / 24px))`).
 *
 * To resolve context-dependent transforms, we need to know the font metrics and viewBox size, so we
 * store a chain of precomputed transforms and deferred operations, and evaluate the final transform
 * inside \ref CssTransform::compute().
 *
 * See https://www.w3.org/TR/css-transforms-1/#two-d-transform-functions for more details about CSS
 * transforms.
 *
 * CssTransform is parsed by \ref donner::svg::parser::CssTransformParser.
 */
class CssTransform {
public:
  /**
   * Construct an empty transform set to identity.
   */
  CssTransform() = default;

  /**
   * Construct a transform initialized with the given transform.
   *
   * @param transform Initial transform.
   */
  explicit CssTransform(const Transform2d& transform) { appendTransform(transform); }

  /**
   * Stores a precomputed transform.
   */
  struct Simple {
    Transform2d transform;  ///< Transform to apply.
  };

  /**
   * Stores a deferred `translate()` operation, which can have two `<length-percentage>` arguments,
   * such as `translate(1em, 30px)` or `translate(calc(var(--inset) + 0.5lh), 0)`.
   */
  struct Translate {
    Lengthd x;  ///< X offset.
    Lengthd y;  ///< Y offset.
  };

  /**
   * Stores a deferred `scale()` / `scaleX()` / `scaleY()` operation whose arguments depend on
   * layout or font metrics (for example, `scale(calc(1lh / 24px))`).
   */
  struct Scale {
    CssMathScalar x;  ///< X scale factor.
    CssMathScalar y;  ///< Y scale factor.
  };

  /**
   * Stores a deferred `rotate()` operation with an angle in radians.
   */
  struct Rotate {
    CssMathScalar angleRadians;  ///< Rotation angle in radians.
  };

  /**
   * Stores a deferred `skew()` / `skewX()` / `skewY()` operation with angles in radians.
   */
  struct Skew {
    CssMathScalar alphaRadians;  ///< X skew angle in radians.
    CssMathScalar betaRadians;   ///< Y skew angle in radians.
  };

  /**
   * Stores a deferred `matrix(a, b, c, d, e, f)` operation.
   */
  struct Matrix {
    std::array<CssMathScalar, 6> data;  ///< Matrix entries in Transform2d order.
  };

  /// A transform or a deferred operation.
  using Element = std::variant<Simple, Translate, Scale, Rotate, Skew, Matrix>;

  /**
   * Compute the final transform from the list of transforms and deferred operations.
   *
   * @param viewBox ViewBox size, used to resolve percentage and viewport units.
   * @param fontMetrics Font metrics, used to resolve font-relative units (`em`, `lh`, `cap`, etc.).
   */
  Transform2d compute(const Box2d& viewBox, const FontMetrics& fontMetrics) const {
    Transform2d result;
    for (const auto& element : elements_) {
      result = ComputeElement(element, viewBox, fontMetrics) * result;
    }
    return result;
  }

  /**
   * Append a transform to the transform chain.
   *
   * @param transform Transform to append.
   */
  void appendTransform(const Transform2d& transform) {
    if (!elements_.empty()) {
      if (Simple* s = std::get_if<Simple>(&elements_.back())) {
        // Match compute(), which left-multiplies each appended step so earlier functions apply
        // after later ones (left-to-right column-matrix product per CSS Transforms 1 section 7).
        s->transform = transform * s->transform;
        isFinite_ = isFinite_ && IsFinite(s->transform);
        return;
      }
    }

    elements_.emplace_back(Simple{transform});
    isFinite_ = isFinite_ && IsFinite(transform);
  }

  /**
   * Append a `translate()` operation to the transform chain.
   *
   * @param x X offset.
   * @param y Y offset.
   */
  void appendTranslate(Lengthd x, Lengthd y) {
    const bool finite =
        (x.hasMathExpr() || std::isfinite(x.value)) && (y.hasMathExpr() || std::isfinite(y.value));
    elements_.emplace_back(Translate{std::move(x), std::move(y)});
    isFinite_ = isFinite_ && finite;
  }

  /**
   * Append a `scale()` operation, folding immediately when both factors are constant.
   */
  void appendScale(CssMathScalar x, CssMathScalar y) {
    if (x.isConstant() && y.isConstant()) {
      appendTransform(Transform2d::Scale(Vector2d(x.constantValue, y.constantValue)));
      return;
    }
    const bool finite = (!x.isConstant() || std::isfinite(x.constantValue)) &&
                        (!y.isConstant() || std::isfinite(y.constantValue));
    elements_.emplace_back(Scale{std::move(x), std::move(y)});
    isFinite_ = isFinite_ && finite;
  }

  /**
   * Append a `rotate()` operation, folding immediately when the angle is constant.
   */
  void appendRotate(CssMathScalar angleRadians) {
    if (angleRadians.isConstant()) {
      appendTransform(Transform2d::Rotate(angleRadians.constantValue));
      return;
    }
    elements_.emplace_back(Rotate{std::move(angleRadians)});
  }

  /**
   * Append a `skew()` operation, folding immediately when both angles are constant.
   */
  void appendSkew(CssMathScalar alphaRadians, CssMathScalar betaRadians) {
    if (alphaRadians.isConstant() && betaRadians.isConstant()) {
      Transform2d parentFromLocal;
      parentFromLocal.data[2] = std::tan(alphaRadians.constantValue);
      parentFromLocal.data[1] = std::tan(betaRadians.constantValue);
      appendTransform(parentFromLocal);
      return;
    }
    const bool finite = (!alphaRadians.isConstant() || std::isfinite(alphaRadians.constantValue)) &&
                        (!betaRadians.isConstant() || std::isfinite(betaRadians.constantValue));
    elements_.emplace_back(Skew{std::move(alphaRadians), std::move(betaRadians)});
    isFinite_ = isFinite_ && finite;
  }

  /**
   * Append a `matrix()` operation, folding immediately when all six entries are constant.
   */
  void appendMatrix(std::array<CssMathScalar, 6> data) {
    const bool allConstant = std::all_of(data.begin(), data.end(),
                                         [](const CssMathScalar& s) { return s.isConstant(); });
    if (allConstant) {
      Transform2d parentFromLocal(Transform2d::uninitialized);
      for (size_t i = 0; i < 6; ++i) {
        parentFromLocal.data[i] = data[i].constantValue;
      }
      appendTransform(parentFromLocal);
      return;
    }
    const bool finite = std::all_of(data.begin(), data.end(), [](const CssMathScalar& s) {
      return !s.isConstant() || std::isfinite(s.constantValue);
    });
    elements_.emplace_back(Matrix{std::move(data)});
    isFinite_ = isFinite_ && finite;
  }

  /**
   * Returns true if every component of the stored transform chain is finite. Parsers use this to
   * reject transforms whose values overflowed, so infinite or NaN values never reach layout.
   *
   * This is tracked as elements are appended, so checking it after every append stays linear in
   * the length of the chain.
   */
  bool isFinite() const { return isFinite_; }

private:
  static Transform2d ComputeStep(const Simple& simple, const Box2d&, const FontMetrics&) {
    return simple.transform;
  }
  static Transform2d ComputeStep(const Translate& translate, const Box2d& viewBox,
                                 const FontMetrics& fontMetrics) {
    return Transform2d::Translate(
        Vector2d(translate.x.toPixels(viewBox, fontMetrics, Lengthd::Extent::X),
                 translate.y.toPixels(viewBox, fontMetrics, Lengthd::Extent::Y)));
  }
  static Transform2d ComputeStep(const Scale& scale, const Box2d& viewBox,
                                 const FontMetrics& fontMetrics) {
    const double sx = scale.x.evaluate(viewBox, fontMetrics, Lengthd::Extent::X);
    const double sy = scale.y.evaluate(viewBox, fontMetrics, Lengthd::Extent::Y);
    return (std::isfinite(sx) && std::isfinite(sy)) ? Transform2d::Scale(Vector2d(sx, sy))
                                                    : Transform2d();
  }
  static Transform2d ComputeStep(const Rotate& rotate, const Box2d& viewBox,
                                 const FontMetrics& fontMetrics) {
    const double angle = rotate.angleRadians.evaluate(viewBox, fontMetrics);
    return std::isfinite(angle) ? Transform2d::Rotate(angle) : Transform2d();
  }
  static Transform2d ComputeStep(const Skew& skew, const Box2d& viewBox,
                                 const FontMetrics& fontMetrics) {
    const double alpha = skew.alphaRadians.evaluate(viewBox, fontMetrics);
    const double beta = skew.betaRadians.evaluate(viewBox, fontMetrics);
    if (!std::isfinite(alpha) || !std::isfinite(beta)) {
      return Transform2d();
    }
    Transform2d parentFromLocal;
    parentFromLocal.data[2] = std::tan(alpha);
    parentFromLocal.data[1] = std::tan(beta);
    return IsFinite(parentFromLocal) ? parentFromLocal : Transform2d();
  }
  static Transform2d ComputeStep(const Matrix& matrix, const Box2d& viewBox,
                                 const FontMetrics& fontMetrics) {
    Transform2d parentFromLocal(Transform2d::uninitialized);
    for (size_t i = 0; i < 6; ++i) {
      parentFromLocal.data[i] = matrix.data[i].evaluate(viewBox, fontMetrics);
    }
    return IsFinite(parentFromLocal) ? parentFromLocal : Transform2d();
  }
  static Transform2d ComputeElement(const Element& element, const Box2d& viewBox,
                                    const FontMetrics& fontMetrics) {
    return std::visit([&](const auto& op) { return ComputeStep(op, viewBox, fontMetrics); },
                      element);
  }

  /// Returns true if every component of \p destFromSource is finite.
  static bool IsFinite(const Transform2d& destFromSource) {
    return std::all_of(std::begin(destFromSource.data), std::end(destFromSource.data),
                       [](double value) { return std::isfinite(value); });
  }

  std::vector<Element> elements_;
  bool isFinite_ = true;  //!< True if every element appended so far is finite.
};

}  // namespace donner::svg
