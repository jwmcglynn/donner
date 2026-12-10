#pragma once
/// @file

#include <array>
#include <cstddef>
#include <ostream>
#include <span>
#include <utility>
#include <vector>

#include "donner/base/Box.h"
#include "donner/base/SmallVector.h"
#include "donner/base/Vector2.h"

namespace donner {

/**
 * @defgroup bezier_utils Bezier Utilities
 *
 * Free functions for evaluating, splitting, approximating, and computing bounding boxes of
 * quadratic and cubic Bezier curves.
 *
 * These are used by the GPU rendering backend (Geode) for path processing.
 *
 * @{
 */

/**
 * Sample a unit cubic timing curve by elapsed time, inverting its horizontal coordinate.
 *
 * @param progress Elapsed fraction in [0, 1].
 * @param controls Two control points in x1, y1, x2, y2 order, all in [0, 1].
 * @return Eased fraction at the requested time.
 */
double SampleTimingBezier(double progress, std::span<const double, 4> controls);

/**
 * Evaluate a quadratic Bezier curve at parameter \p t using the standard basis expansion.
 *
 * \f$ B(t) = (1-t)^2 p_0 + 2t(1-t) p_1 + t^2 p_2 \f$
 *
 * @param p0 Start point.
 * @param p1 Control point.
 * @param p2 End point.
 * @param t Parameter in [0, 1].
 * @return The point on the curve at parameter \p t.
 */
Vector2d EvalQuadratic(const Vector2d& p0, const Vector2d& p1, const Vector2d& p2, double t);

/**
 * Evaluate a cubic Bezier curve at parameter \p t using the standard basis expansion.
 *
 * \f$ B(t) = (1-t)^3 p_0 + 3t(1-t)^2 p_1 + 3t^2(1-t) p_2 + t^3 p_3 \f$
 *
 * @param p0 Start point.
 * @param p1 First control point.
 * @param p2 Second control point.
 * @param p3 End point.
 * @param t Parameter in [0, 1].
 * @return The point on the curve at parameter \p t.
 */
Vector2d EvalCubic(const Vector2d& p0, const Vector2d& p1, const Vector2d& p2, const Vector2d& p3,
                   double t);

/**
 * Split a quadratic Bezier curve at parameter \p t using De Casteljau subdivision.
 *
 * Returns two quadratic curves whose union equals the original curve.
 *
 * @param p0 Start point.
 * @param p1 Control point.
 * @param p2 End point.
 * @param t Split parameter in [0, 1].
 * @return A pair of {left, right} point arrays, each describing a quadratic Bezier.
 */
std::pair<std::array<Vector2d, 3>, std::array<Vector2d, 3>> SplitQuadratic(const Vector2d& p0,
                                                                           const Vector2d& p1,
                                                                           const Vector2d& p2,
                                                                           double t);

/**
 * Split a cubic Bezier curve at parameter \p t using De Casteljau subdivision.
 *
 * Returns two cubic curves whose union equals the original curve.
 *
 * @param p0 Start point.
 * @param p1 First control point.
 * @param p2 Second control point.
 * @param p3 End point.
 * @param t Split parameter in [0, 1].
 * @return A pair of {left, right} point arrays, each describing a cubic Bezier.
 */
std::pair<std::array<Vector2d, 4>, std::array<Vector2d, 4>> SplitCubic(
    const Vector2d& p0, const Vector2d& p1, const Vector2d& p2, const Vector2d& p3, double t);

/**
 * Approximate a cubic Bezier curve as a sequence of quadratic Bezier curves within a given
 * tolerance.
 *
 * Appends quadratic control-point pairs (control, end) to \p out. The start point of each
 * quadratic is the end point of the previous one (or \p p0 for the first). Uses recursive
 * subdivision with a maximum depth of 10 to avoid infinite loops.
 *
 * @param p0 Start point.
 * @param p1 First control point.
 * @param p2 Second control point.
 * @param p3 End point.
 * @param tolerance Maximum allowed distance between the cubic and its quadratic approximation.
 * @param[out] out Output vector to which (control, end) point pairs are appended.
 */
void ApproximateCubicWithQuadratics(const Vector2d& p0, const Vector2d& p1, const Vector2d& p2,
                                    const Vector2d& p3, double tolerance,
                                    std::vector<Vector2d>& out);

/**
 * Bounded variant of \ref ApproximateCubicWithQuadratics.
 *
 * \p maximumOutputPoints caps the total size of \p out, including any points it already holds.
 * On failure \p out may keep the quadratics appended before the cap was reached.
 *
 * @param p0 Start point.
 * @param p1 First control point.
 * @param p2 Second control point.
 * @param p3 End point.
 * @param tolerance Maximum allowed distance between the cubic and its quadratic approximation.
 * @param maximumOutputPoints Maximum size of \p out after appending.
 * @param[out] out Output vector to which (control, end) point pairs are appended.
 * @return False without exceeding \p maximumOutputPoints when the approximation needs more
 * points than the caller can retain.
 */
bool ApproximateCubicWithQuadratics(const Vector2d& p0, const Vector2d& p1, const Vector2d& p2,
                                    const Vector2d& p3, double tolerance,
                                    std::size_t maximumOutputPoints, std::vector<Vector2d>& out);

/**
 * Find parameter values where the Y-derivative is zero for a quadratic Bezier curve.
 *
 * These are the Y-monotonic split points. Returns 0 or 1 parameter values in the open interval
 * (0, 1).
 *
 * @param p0 Start point.
 * @param p1 Control point.
 * @param p2 End point.
 * @return A SmallVector containing 0 or 1 parameter values.
 */
SmallVector<double, 1> QuadraticYExtrema(const Vector2d& p0, const Vector2d& p1,
                                         const Vector2d& p2);

/**
 * Find parameter values where the X-derivative is zero for a quadratic Bezier curve.
 *
 * These are the X-monotonic split points (used by the Slug vertical-ray banding). Returns 0
 * or 1 parameter values in the open interval (0, 1).
 *
 * @param p0 Start point.
 * @param p1 Control point.
 * @param p2 End point.
 * @return A SmallVector containing 0 or 1 parameter values.
 */
SmallVector<double, 1> QuadraticXExtrema(const Vector2d& p0, const Vector2d& p1,
                                         const Vector2d& p2);

/**
 * Find parameter values where the Y-derivative is zero for a cubic Bezier curve.
 *
 * These are the Y-monotonic split points. Returns 0, 1, or 2 parameter values in the open
 * interval (0, 1), sorted in ascending order.
 *
 * @param p0 Start point.
 * @param p1 First control point.
 * @param p2 Second control point.
 * @param p3 End point.
 * @return A SmallVector containing 0 to 2 parameter values.
 */
SmallVector<double, 2> CubicYExtrema(const Vector2d& p0, const Vector2d& p1, const Vector2d& p2,
                                     const Vector2d& p3);

/**
 * Find parameter values where the X-derivative is zero for a cubic Bezier curve.
 *
 * These are the X-monotonic split points (used by the Slug vertical-ray banding). Returns 0,
 * 1, or 2 parameter values in the open interval (0, 1), sorted in ascending order.
 *
 * @param p0 Start point.
 * @param p1 First control point.
 * @param p2 Second control point.
 * @param p3 End point.
 * @return A SmallVector containing 0 to 2 parameter values.
 */
SmallVector<double, 2> CubicXExtrema(const Vector2d& p0, const Vector2d& p1, const Vector2d& p2,
                                     const Vector2d& p3);

/**
 * Compute the tight axis-aligned bounding box of a quadratic Bezier curve.
 *
 * Evaluates the curve at both X and Y extrema (not just the control-point hull) to produce the
 * tightest axis-aligned bounds.
 *
 * @param p0 Start point.
 * @param p1 Control point.
 * @param p2 End point.
 * @return The tight bounding box.
 */
Box2d QuadraticBounds(const Vector2d& p0, const Vector2d& p1, const Vector2d& p2);

/**
 * Compute the tight axis-aligned bounding box of a cubic Bezier curve.
 *
 * Evaluates the curve at both X and Y extrema (not just the control-point hull) to produce the
 * tightest axis-aligned bounds.
 *
 * @param p0 Start point.
 * @param p1 First control point.
 * @param p2 Second control point.
 * @param p3 End point.
 * @return The tight bounding box.
 */
Box2d CubicBounds(const Vector2d& p0, const Vector2d& p1, const Vector2d& p2, const Vector2d& p3);

/// The point of a curve closest to a query point, as returned by \ref NearestPointOnLine and
/// \ref NearestPointOnCubic.
struct CurveNearestPoint {
  double t = 0.0;                     //!< Curve parameter of the nearest point, in [0, 1].
  Vector2d point = Vector2d::Zero();  //!< Position of the nearest point on the curve.
  double distanceSquared = 0.0;       //!< Squared distance from the query to \c point.

  /// Ostream output operator for test diagnostics.
  friend std::ostream& operator<<(std::ostream& os, const CurveNearestPoint& nearest) {
    return os << "CurveNearestPoint(t=" << nearest.t << ", point=" << nearest.point
              << ", distanceSquared=" << nearest.distanceSquared << ")";
  }
};

/**
 * Find the point of the line segment from \p p0 to \p p1 that is closest to \p query.
 *
 * The result is the exact orthogonal projection of \p query onto the segment, clamped to its
 * endpoints. A zero-length segment, or one whose direction or squared length overflows, returns
 * \p p0 with `t = 0`.
 *
 * @param p0 Start point.
 * @param p1 End point.
 * @param query Point to measure from.
 * @return Parameter, position and squared distance of the nearest point.
 */
CurveNearestPoint NearestPointOnLine(const Vector2d& p0, const Vector2d& p1, const Vector2d& query);

/**
 * Find the point of a cubic Bezier curve that is closest to \p query.
 *
 * The search evaluates 65 uniformly spaced parameters (`t = i / 64`), then refines around the best
 * sample with a ternary search over `[t - 1/64, t + 1/64]` (clamped to [0, 1]). The refined point
 * is returned unless the best sample is strictly closer.
 *
 * Accuracy contract:
 * - Let `d*` be the exact minimum distance from \p query to the curve and
 *   `L = 3 * max(|p1 - p0|, |p2 - p1|, |p3 - p2|)`, an upper bound on the curve's speed `|B'(t)|`.
 *   The returned distance never exceeds `d* + L / 128`: the true nearest parameter lies within
 *   1/128 of a sample, and the result is never farther than the best sample.
 * - When the distance is unimodal inside the refined bracket (the usual case for a query near the
 *   curve, such as a pointer hit test), the returned parameter is within 1e-6 of that local
 *   minimum.
 *
 * @param p0 Start point.
 * @param p1 First control point.
 * @param p2 Second control point.
 * @param p3 End point.
 * @param query Point to measure from.
 * @return Parameter, position and squared distance of the nearest point found.
 */
CurveNearestPoint NearestPointOnCubic(const Vector2d& p0, const Vector2d& p1, const Vector2d& p2,
                                      const Vector2d& p3, const Vector2d& query);

/** @} */

}  // namespace donner
