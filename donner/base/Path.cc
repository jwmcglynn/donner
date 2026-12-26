#include "donner/base/Path.h"

#include <algorithm>
#include <cmath>
#include <initializer_list>
#include <limits>
#include <optional>
#include <span>
#include <utility>

#include "donner/base/BezierUtils.h"
#include "donner/base/FormatNumber.h"
#include "donner/base/MathUtils.h"
#include "donner/base/Utils.h"

namespace donner {

// ============================================================================
// Path
// ============================================================================

std::ostream& operator<<(std::ostream& os, Path::Verb verb) {
  switch (verb) {
    case Path::Verb::MoveTo: return os << "MoveTo";
    case Path::Verb::LineTo: return os << "LineTo";
    case Path::Verb::QuadTo: return os << "QuadTo";
    case Path::Verb::CurveTo: return os << "CurveTo";
    case Path::Verb::ClosePath: return os << "ClosePath";
  }
  return os << "Unknown";
}

std::ostream& operator<<(std::ostream& os, const Path::Command& command) {
  return os << "Command {" << command.verb << ", " << command.pointIndex << "}";
}

Box2d Path::bounds() const {
  if (points_.empty()) {
    return Box2d();
  }

  Box2d box = Box2d::CreateEmpty(points_[0]);

  for (const auto& cmd : commands_) {
    switch (cmd.verb) {
      case Verb::MoveTo:
      case Verb::LineTo: box.addPoint(points_[cmd.pointIndex]); break;

      case Verb::QuadTo: {
        // Find the start point (previous command's end point or the moveTo).
        const Vector2d& start =
            (cmd.pointIndex >= 2)
                ? points_[cmd.pointIndex - 1]
                : (cmd.pointIndex >= 1 ? points_[cmd.pointIndex - 1] : points_[0]);
        const Vector2d& control = points_[cmd.pointIndex];
        const Vector2d& end = points_[cmd.pointIndex + 1];
        const Box2d qBounds = QuadraticBounds(start, control, end);
        box.addPoint(qBounds.topLeft);
        box.addPoint(qBounds.bottomRight);
        break;
      }

      case Verb::CurveTo: {
        const Vector2d& start = (cmd.pointIndex >= 1) ? points_[cmd.pointIndex - 1] : points_[0];
        const Vector2d& c1 = points_[cmd.pointIndex];
        const Vector2d& c2 = points_[cmd.pointIndex + 1];
        const Vector2d& end = points_[cmd.pointIndex + 2];
        const Box2d cBounds = CubicBounds(start, c1, c2, end);
        box.addPoint(cBounds.topLeft);
        box.addPoint(cBounds.bottomRight);
        break;
      }

      case Verb::ClosePath: break;
    }
  }

  return box;
}

Path Path::transformed(const Transform2d& transform) const {
  Path result;
  result.commands_ = commands_;
  result.points_.reserve(points_.size());
  for (const Vector2d& point : points_) {
    result.points_.push_back(transform.transformPosition(point));
  }

  return result;
}

Box2d Path::transformedBounds(const Transform2d& transform) const {
  if (points_.empty()) {
    return Box2d();
  }

  const auto transformedPoint = [&transform](const Vector2d& point) {
    return transform.transformPosition(point);
  };

  Box2d box = Box2d::CreateEmpty(transformedPoint(points_[0]));

  for (const auto& cmd : commands_) {
    switch (cmd.verb) {
      case Verb::MoveTo:
      case Verb::LineTo: box.addPoint(transformedPoint(points_[cmd.pointIndex])); break;

      case Verb::QuadTo: {
        const Vector2d start = transformedPoint(
            (cmd.pointIndex >= 2)
                ? points_[cmd.pointIndex - 1]
                : (cmd.pointIndex >= 1 ? points_[cmd.pointIndex - 1] : points_[0]));
        const Vector2d control = transformedPoint(points_[cmd.pointIndex]);
        const Vector2d end = transformedPoint(points_[cmd.pointIndex + 1]);
        const Box2d qBounds = QuadraticBounds(start, control, end);
        box.addPoint(qBounds.topLeft);
        box.addPoint(qBounds.bottomRight);
        break;
      }

      case Verb::CurveTo: {
        const Vector2d start =
            transformedPoint((cmd.pointIndex >= 1) ? points_[cmd.pointIndex - 1] : points_[0]);
        const Vector2d c1 = transformedPoint(points_[cmd.pointIndex]);
        const Vector2d c2 = transformedPoint(points_[cmd.pointIndex + 1]);
        const Vector2d end = transformedPoint(points_[cmd.pointIndex + 2]);
        const Box2d cBounds = CubicBounds(start, c1, c2, end);
        box.addPoint(cBounds.topLeft);
        box.addPoint(cBounds.bottomRight);
        break;
      }

      case Verb::ClosePath: break;
    }
  }

  return box;
}

namespace {

bool IsFiniteVector(const Vector2d& value) {
  return std::isfinite(value.x) && std::isfinite(value.y);
}

/// Largest width-based step count for one round stroke piece.
constexpr int kMaximumWidthRoundStrokeSubdivisionSteps = 4096;
/// Bounds the work of one round stroke piece. At a 0.25 tolerance it admits the chords that a
/// half-turn cap or reversal join needs up to a radius of about 5.4e7, and that a full-turn dot
/// needs up to a radius of about 1.4e7.
constexpr int kMaximumRoundStrokeSubdivisionSteps = 16384;

/// Returns the number of equal chords that keep an arc of @p radius sweeping @p sweep radians
/// within @p flattenTolerance of the true arc, as a real number to be rounded up.
///
/// A chord spanning angle a deviates from its arc by radius * (1 - cos(a / 2)), which equals
/// 2 * radius * sin^2(a / 4), so the widest admissible chord spans
/// 4 * asin(sqrt(flattenTolerance / (2 * radius))). This form stays accurate when the tolerance
/// is many orders of magnitude below the radius, where 1 - flattenTolerance / radius rounds to 1.
double RoundStrokeStepsForTolerance(double radius, double sweep, double flattenTolerance) {
  const double ratio = flattenTolerance / (2.0 * radius);
  if (!(ratio < 1.0)) {
    return 0.0;
  }
  return Abs(sweep) / (4.0 * std::asin(std::sqrt(ratio)));
}

/// Returns the subdivision steps for a round stroke piece: an arc of @p radius sweeping
/// @p sweep radians around @p center. The piece gets the larger of @p widthSteps, the
/// width-based density capped at kMaximumWidthRoundStrokeSubdivisionSteps, and the chords that
/// keep it within @p flattenTolerance of the arc, the same bound curve flattening uses. The
/// tolerance therefore only ever refines the width-based density. The result is clamped to
/// [@p minimumSteps, kMaximumRoundStrokeSubdivisionSteps].
///
/// The steps are also limited to the arc length divided by the spacing between adjacent doubles
/// at the center's largest coordinate, so the chord angle is at most spacing / radius. The
/// chords then deviate from the true arc by at most radius * angle^2 / 8 <=
/// spacing^2 / (8 * radius), which is a quarter spacing or less once the radius reaches half a
/// spacing. Every corner of the piece is already rounded by up to half a spacing in that axis,
/// so the deviation stays inside the error the piece already has. It is not zero in a more
/// finely resolved axis; it is only smaller than the coarse axis's rounding. A radius below a
/// quarter spacing rounds every corner back onto the center's coordinate in the coarse axis, so
/// the piece is discarded as degenerate and any steps beyond the minimum are wasted work.
///
/// The width-based density asks for chords about pi / 2 units long and the tolerance for chords
/// about sqrt(8 * flattenTolerance * radius) long, so this limit binds only once the spacing
/// exceeds the shorter of the two.
int BoundedRoundStrokeSubdivisionSteps(const Vector2d& center, double radius, double sweep,
                                       double widthSteps, double flattenTolerance,
                                       int minimumSteps) {
  double requestedSteps =
      std::max(std::min(widthSteps, static_cast<double>(kMaximumWidthRoundStrokeSubdivisionSteps)),
               RoundStrokeStepsForTolerance(radius, sweep, flattenTolerance));
  const double magnitude = std::max(Abs(center.x), Abs(center.y));
  const double spacing =
      std::nextafter(magnitude, std::numeric_limits<double>::infinity()) - magnitude;
  const double representableSteps = Abs(sweep) * radius / spacing;
  if (representableSteps < requestedSteps) {
    requestedSteps = representableSteps;
  }
  if (!(requestedSteps > static_cast<double>(minimumSteps))) {
    return minimumSteps;
  }
  if (requestedSteps >= static_cast<double>(kMaximumRoundStrokeSubdivisionSteps)) {
    return kMaximumRoundStrokeSubdivisionSteps;
  }
  return static_cast<int>(std::ceil(requestedSteps));
}

constexpr double kPathLengthTolerance = 0.001;

class GeometryQueryWorkBudget {
public:
  explicit GeometryQueryWorkBudget(std::size_t maximumWork = Path::kMaximumGeometryQueryWork)
      : maximumWork_(std::min(maximumWork, Path::kMaximumGeometryQueryWork)) {}

  bool consume() {
    if (consumed_ >= maximumWork_) {
      return false;
    }
    ++consumed_;
    return true;
  }

  std::size_t consumed() const { return consumed_; }

private:
  std::size_t maximumWork_ = 0;
  std::size_t consumed_ = 0;
};

/// Approximate the arc length of a cubic Bezier and retain its adaptive samples.
template <typename AppendSample>
std::optional<double> SubdivideCubicLength(const std::array<Vector2d, 4>& pts, double tolerance,
                                           int depth, double tStart, double tEnd,
                                           GeometryQueryWorkBudget& workBudget,
                                           double& cumulativeLength, AppendSample& appendSample) {
  if (!workBudget.consume()) {
    return std::nullopt;
  }

  const double chordLength = (pts[3] - pts[0]).length();
  const double netLength =
      (pts[1] - pts[0]).length() + (pts[2] - pts[1]).length() + (pts[3] - pts[2]).length();
  const Vector2d chordThird = (pts[3] - pts[0]) / 3.0;
  const double parameterizationDeviation = std::max(
      (pts[1] - (pts[0] + chordThird)).length(), (pts[2] - (pts[0] + chordThird * 2.0)).length());

  if ((netLength - chordLength) <= tolerance && parameterizationDeviation <= tolerance) {
    const double length = (netLength + chordLength) / 2.0;
    cumulativeLength += length;
    if (!std::isfinite(cumulativeLength) || !appendSample(tEnd, cumulativeLength)) {
      return std::nullopt;
    }
    return length;
  }
  if (depth >= Path::kMaximumArcLengthSubdivisionDepth) {
    return std::nullopt;
  }

  // De Casteljau subdivision at t=0.5.
  const Vector2d p01 = (pts[0] + pts[1]) * 0.5;
  const Vector2d p12 = (pts[1] + pts[2]) * 0.5;
  const Vector2d p23 = (pts[2] + pts[3]) * 0.5;
  const Vector2d p012 = (p01 + p12) * 0.5;
  const Vector2d p123 = (p12 + p23) * 0.5;
  const Vector2d p0123 = (p012 + p123) * 0.5;

  const std::array<Vector2d, 4> left = {pts[0], p01, p012, p0123};
  const std::array<Vector2d, 4> right = {p0123, p123, p23, pts[3]};
  const double tMid = (tStart + tEnd) * 0.5;

  const auto leftLength = SubdivideCubicLength(left, tolerance, depth + 1, tStart, tMid, workBudget,
                                               cumulativeLength, appendSample);
  if (!leftLength.has_value()) {
    return std::nullopt;
  }

  const auto rightLength = SubdivideCubicLength(right, tolerance, depth + 1, tMid, tEnd, workBudget,
                                                cumulativeLength, appendSample);
  if (!rightLength.has_value()) {
    return std::nullopt;
  }

  return *leftLength + *rightLength;
}

/// Evaluate a cubic Bezier at parameter \p t.
Vector2d evalCubic(const std::array<Vector2d, 4>& pts, double t) {
  const double s = 1.0 - t;
  return s * s * s * pts[0] + 3.0 * s * s * t * pts[1] + 3.0 * s * t * t * pts[2] +
         t * t * t * pts[3];
}

/// Evaluate the tangent (first derivative) of a cubic Bezier at parameter \p t.
Vector2d evalCubicTangent(const std::array<Vector2d, 4>& pts, double t) {
  const double s = 1.0 - t;
  return 3.0 *
         (s * s * (pts[1] - pts[0]) + 2.0 * s * t * (pts[2] - pts[1]) + t * t * (pts[3] - pts[2]));
}

Vector2d evalMeasuredCubicTangent(const std::array<Vector2d, 4>& pts, double t) {
  const Vector2d tangent = evalCubicTangent(pts, t);
  if (tangent.x != 0.0 || tangent.y != 0.0) {
    return tangent;
  }
  if (t == 0.0) {
    for (size_t index = 1; index < pts.size(); ++index) {
      if (pts[index].x != pts[0].x || pts[index].y != pts[0].y) {
        return pts[index] - pts[0];
      }
    }
  } else if (t == 1.0) {
    for (size_t index = pts.size() - 1; index-- > 0;) {
      if (pts[index].x != pts[3].x || pts[index].y != pts[3].y) {
        return pts[3] - pts[index];
      }
    }
  }
  return tangent;
}

/// Get the end point of command at index \p i.
Vector2d endPointOfCommand(const std::vector<Path::Command>& commands,
                           const std::vector<Vector2d>& points, size_t i) {
  const auto& cmd = commands[i];
  switch (cmd.verb) {
    case Path::Verb::MoveTo: return points[cmd.pointIndex];
    case Path::Verb::LineTo: return points[cmd.pointIndex];
    case Path::Verb::QuadTo: return points[cmd.pointIndex + 1];
    case Path::Verb::CurveTo: return points[cmd.pointIndex + 2];
    case Path::Verb::ClosePath: {
      // Walk backwards to find the last MoveTo.
      for (size_t j = i; j-- > 0;) {
        if (commands[j].verb == Path::Verb::MoveTo) {
          return points[commands[j].pointIndex];
        }
      }
      return points.empty() ? Vector2d() : points[0];
    }
  }
  return Vector2d();
}

/// Get the start point of command at index \p i (end point of the previous command).
Vector2d startPointOfCommand(const std::vector<Path::Command>& commands,
                             const std::vector<Vector2d>& points, size_t i) {
  if (i == 0) {
    return points.empty() ? Vector2d() : points[0];
  }
  return endPointOfCommand(commands, points, i - 1);
}

template <typename SegmentVector, typename ArcSampleVector>
void InvalidateMeasurement(bool& valid, double& totalLength, SegmentVector& segments,
                           ArcSampleVector& arcSamples) {
  valid = false;
  totalLength = std::numeric_limits<double>::infinity();
  SegmentVector().swap(segments);
  ArcSampleVector().swap(arcSamples);
}

template <typename ArcSampleVector, typename RetainedBytes>
bool AppendMeasuredArcSample(ArcSampleVector& arcSamples, RetainedBytes&& retainedBytes, double t,
                             double length) {
  const std::size_t required = arcSamples.size() + 1;
  if (required > arcSamples.capacity()) {
    const auto retained = retainedBytes();
    if (!retained.has_value() || *retained > Path::kMaximumMeasuredPathRetainedBytes) {
      return false;
    }
    const std::size_t availableBytes = Path::kMaximumMeasuredPathRetainedBytes - *retained;
    const std::size_t maximumAdditionalSamples =
        availableBytes / sizeof(typename ArcSampleVector::value_type);
    if (maximumAdditionalSamples == 0) {
      return false;
    }
    const std::size_t maximumCapacity = arcSamples.capacity() + maximumAdditionalSamples;
    const std::size_t doubled = arcSamples.capacity() == 0 ? 8 : arcSamples.capacity() * 2;
    const std::size_t newCapacity = std::min(maximumCapacity, std::max(required, doubled));
    if (newCapacity < required) {
      return false;
    }
    arcSamples.reserve(newCapacity);
    const auto grownRetained = retainedBytes();
    if (!grownRetained.has_value() || *grownRetained > Path::kMaximumMeasuredPathRetainedBytes) {
      return false;
    }
  }
  arcSamples.push_back(typename ArcSampleVector::value_type{t, length});
  return true;
}

template <typename SegmentVector, typename SegmentType>
void AppendMeasuredLine(SegmentVector& segments, SegmentType lineType, double& totalLength,
                        bool& valid, const Vector2d& start, const Vector2d& end,
                        bool connectedToPrevious) {
  const double segmentLength = start.distance(end);
  if (!std::isfinite(segmentLength) ||
      segmentLength > std::numeric_limits<double>::max() - totalLength) {
    valid = false;
    totalLength = std::numeric_limits<double>::infinity();
    return;
  }
  segments.push_back(typename SegmentVector::value_type{lineType,
                                                        {start, end, Vector2d(), Vector2d()},
                                                        totalLength,
                                                        totalLength + segmentLength,
                                                        0,
                                                        0,
                                                        connectedToPrevious});
  totalLength += segmentLength;
}

template <typename SegmentVector, typename ArcSampleVector, typename SegmentType,
          typename RetainedBytes>
void AppendMeasuredCubic(SegmentVector& segments, ArcSampleVector& arcSamples,
                         SegmentType cubicType, double& totalLength, bool& valid,
                         GeometryQueryWorkBudget& workBudget,
                         const std::array<Vector2d, 4>& cubicPoints, bool connectedToPrevious,
                         RetainedBytes&& retainedBytes) {
  const std::size_t firstSample = arcSamples.size();
  const auto appendSample = [&](double t, double length) {
    return AppendMeasuredArcSample(arcSamples, retainedBytes, t, length);
  };
  if (!appendSample(0.0, 0.0)) {
    valid = false;
    return;
  }
  double cumulativeLength = 0.0;
  const auto segmentLength = SubdivideCubicLength(cubicPoints, kPathLengthTolerance, 0, 0.0, 1.0,
                                                  workBudget, cumulativeLength, appendSample);
  if (!segmentLength.has_value()) {
    arcSamples.resize(firstSample);
    valid = false;
    return;
  }
  // Use the same ordered cumulative length retained by the arc samples.
  if (!std::isfinite(cumulativeLength) ||
      cumulativeLength > std::numeric_limits<double>::max() - totalLength) {
    arcSamples.resize(firstSample);
    valid = false;
    totalLength = std::numeric_limits<double>::infinity();
    return;
  }
  segments.push_back(typename SegmentVector::value_type{
      cubicType, cubicPoints, totalLength, totalLength + cumulativeLength, firstSample,
      arcSamples.size() - firstSample, connectedToPrevious});
  totalLength += cumulativeLength;
}

template <typename AddLine, typename AddCubic>
void MeasureCommand(const Path::Command& command, std::span<const Vector2d> points,
                    Vector2d& currentPoint, Vector2d& subpathStart, AddLine&& addLine,
                    AddCubic&& addCubic, bool& connectedToPrevious) {
  switch (command.verb) {
    case Path::Verb::MoveTo:
      currentPoint = points[command.pointIndex];
      subpathStart = currentPoint;
      connectedToPrevious = false;
      break;
    case Path::Verb::LineTo: {
      const Vector2d& end = points[command.pointIndex];
      addLine(currentPoint, end, connectedToPrevious);
      currentPoint = end;
      connectedToPrevious = true;
      break;
    }
    case Path::Verb::QuadTo: {
      const Vector2d& control = points[command.pointIndex];
      const Vector2d& end = points[command.pointIndex + 1];
      const Vector2d c1 = currentPoint + (control - currentPoint) * (2.0 / 3.0);
      const Vector2d c2 = end + (control - end) * (2.0 / 3.0);
      addCubic(std::array<Vector2d, 4>{currentPoint, c1, c2, end}, connectedToPrevious);
      currentPoint = end;
      connectedToPrevious = true;
      break;
    }
    case Path::Verb::CurveTo: {
      const Vector2d& end = points[command.pointIndex + 2];
      addCubic(std::array<Vector2d, 4>{currentPoint, points[command.pointIndex],
                                       points[command.pointIndex + 1], end},
               connectedToPrevious);
      currentPoint = end;
      connectedToPrevious = true;
      break;
    }
    case Path::Verb::ClosePath:
      addLine(currentPoint, subpathStart, connectedToPrevious);
      currentPoint = subpathStart;
      connectedToPrevious = true;
      break;
  }
}

template <typename AddLine, typename AddCubic>
void MeasureCommands(std::span<const Path::Command> commands, std::span<const Vector2d> points,
                     GeometryQueryWorkBudget& workBudget, Vector2d& endpoint, bool& valid,
                     AddLine&& addLine, AddCubic&& addCubic) {
  Vector2d currentPoint;
  Vector2d subpathStart;
  bool connectedToPrevious = false;
  for (const Path::Command& command : commands) {
    if (!workBudget.consume()) {
      valid = false;
      break;
    }
    MeasureCommand(command, points, currentPoint, subpathStart, addLine, addCubic,
                   connectedToPrevious);
    endpoint = currentPoint;
    if (!valid) {
      break;
    }
  }
}

template <typename Segment>
Path::PointOnPath PointOnMeasuredLine(const Segment& segment, double remaining,
                                      double segmentLength) {
  const Vector2d& start = segment.points[0];
  const Vector2d& end = segment.points[1];
  const double t = segmentLength > 0.0 ? remaining / segmentLength : 0.0;
  const Vector2d tangent = end - start;
  return {start + tangent * t, tangent, std::atan2(tangent.y, tangent.x), true};
}

/// Integrate the raw cubic speed with a fixed five-point Gauss-Legendre rule.
double IntegrateCubicSpeed(const std::array<Vector2d, 4>& points, double start, double end) {
  constexpr std::array<std::pair<double, double>, 5> kNodesAndWeights = {
      {{0.0, 0.5688888888888889},
       {-0.5384693101056831, 0.4786286704993665},
       {0.5384693101056831, 0.4786286704993665},
       {-0.9061798459386640, 0.2369268850561891},
       {0.9061798459386640, 0.2369268850561891}}};
  const double halfSpan = (end - start) * 0.5;
  const double midpoint = start + halfSpan;
  double weightedSpeed = 0.0;
  for (const auto& [node, weight] : kNodesAndWeights) {
    const Vector2d tangent = evalCubicTangent(points, midpoint + halfSpan * node);
    weightedSpeed += weight * std::hypot(tangent.x, tangent.y);
  }
  return halfSpan * weightedSpeed;
}

/// Refine only where h*M/v0 <= 1/8 and L/(h*v0) is in [7/8, 9/8], with bracket span h,
/// maximum acceleration M, initial speed v0, and retained increment L. Positive quadrature
/// weights then bound the one-step map's derivative above zero. Decide per bracket so that
/// rejected brackets use linear interpolation uniformly.
bool CanRefineCubicParameter(const std::array<Vector2d, 4>& points, double start, double end,
                             double sampleLength) {
  const double span = end - start;
  const Vector2d tangent = evalCubicTangent(points, start);
  const double speed = std::hypot(tangent.x, tangent.y);
  const double nominalLength = span * speed;
  if (!(speed > 0.0) || !std::isfinite(speed) || !(nominalLength > 0.0) ||
      !std::isfinite(nominalLength)) {
    return false;
  }
  const double relativeLength = sampleLength / nominalLength;
  if (!std::isfinite(relativeLength) || relativeLength < 0.875 || relativeLength > 1.125) {
    return false;
  }
  const Vector2d firstDifference = points[1] - points[0];
  const Vector2d secondDifference = points[2] - points[1];
  const Vector2d thirdDifference = points[3] - points[2];
  const Vector2d initialAcceleration = secondDifference - firstDifference;
  const Vector2d finalAcceleration = thirdDifference - secondDifference;
  const double initialAccelerationMagnitude =
      std::hypot(initialAcceleration.x, initialAcceleration.y);
  const double finalAccelerationMagnitude = std::hypot(finalAcceleration.x, finalAcceleration.y);
  const double maximumAcceleration =
      6.0 * std::max(initialAccelerationMagnitude, finalAccelerationMagnitude);
  const double speedVariation = span * maximumAcceleration;
  return std::isfinite(initialAccelerationMagnitude) && std::isfinite(finalAccelerationMagnitude) &&
         std::isfinite(speedVariation) && speedVariation <= speed * 0.125;
}

/// Refine once within an admitted sample bracket without changing its retained length.
double RefineCubicParameter(const std::array<Vector2d, 4>& points, double start, double end,
                            double targetLength, double t) {
  const double span = t - start;
  if (!(span > 0.0) || !std::isfinite(span)) {
    return t;
  }
  const Vector2d tangent = evalCubicTangent(points, t);
  const double speed = std::hypot(tangent.x, tangent.y);
  if (!(speed > 0.0) || !std::isfinite(speed)) {
    return t;
  }
  const double length = IntegrateCubicSpeed(points, start, t);
  if (!(length > 0.0) || !std::isfinite(length)) {
    return t;
  }
  const double refined = t - (length - targetLength) / speed;
  return std::isfinite(refined) ? std::clamp(refined, start, end) : t;
}

template <typename ArcSampleIterator>
double InterpolateArcSampleParameter(const std::array<Vector2d, 4>& points,
                                     ArcSampleIterator samplesBegin, ArcSampleIterator sample,
                                     double remaining) {
  double t = sample->t;
  if (sample == samplesBegin || remaining == sample->length) {
    return t;
  }
  const auto& previous = *std::prev(sample);
  const double sampleLength = sample->length - previous.length;
  if (sampleLength > 0.0) {
    const double fraction = (remaining - previous.length) / sampleLength;
    t = previous.t + (sample->t - previous.t) * fraction;
    if (CanRefineCubicParameter(points, previous.t, sample->t, sampleLength)) {
      t = RefineCubicParameter(points, previous.t, sample->t, remaining - previous.length, t);
    }
  }
  return t;
}

template <typename Segment, typename ArcSampleVector>
Path::PointOnPath PointOnMeasuredCubic(const Segment& segment, const ArcSampleVector& arcSamples,
                                       double remaining, const Vector2d& endpoint) {
  const auto samplesBegin = arcSamples.begin() + static_cast<std::ptrdiff_t>(segment.firstSample);
  const auto samplesEnd = samplesBegin + static_cast<std::ptrdiff_t>(segment.sampleCount);
  const auto sample = std::lower_bound(
      samplesBegin, samplesEnd, remaining,
      [](const auto& arcSample, double target) { return arcSample.length < target; });
  if (sample == samplesEnd) {
    return {endpoint, {}, 0.0, false};
  }

  const double t = InterpolateArcSampleParameter(segment.points, samplesBegin, sample, remaining);
  const Vector2d point = evalCubic(segment.points, t);
  const Vector2d tangent = evalMeasuredCubicTangent(segment.points, t);
  return {point, tangent, std::atan2(tangent.y, tangent.x), true};
}

}  // namespace

std::optional<std::size_t> Path::MeasuredPath::retainedBytes() const {
  constexpr std::size_t kMaximum = std::numeric_limits<std::size_t>::max();
  if (segments_.capacity() > (kMaximum - sizeof(*this)) / sizeof(Segment)) {
    return std::nullopt;
  }
  const std::size_t withSegments = sizeof(*this) + segments_.capacity() * sizeof(Segment);
  if (arcSamples_.capacity() > (kMaximum - withSegments) / sizeof(ArcSample)) {
    return std::nullopt;
  }
  return withSegments + arcSamples_.capacity() * sizeof(ArcSample);
}

std::optional<std::size_t> Path::measurementBaseRetainedBytes() const {
  constexpr std::size_t kMaximum = std::numeric_limits<std::size_t>::max();
  if (commands_.size() > kMaximumGeometryQueryWork ||
      commands_.size() > (kMaximum - sizeof(MeasuredPath)) / sizeof(MeasuredPath::Segment)) {
    return std::nullopt;
  }
  const std::size_t bytes = sizeof(MeasuredPath) + commands_.size() * sizeof(MeasuredPath::Segment);
  return bytes <= kMaximumMeasuredPathRetainedBytes ? std::optional(bytes) : std::nullopt;
}

std::optional<std::size_t> Path::measurementRetainedBytesUpperBound(
    std::size_t maximumWorkUnits) const {
  const auto base = measurementBaseRetainedBytes();
  if (!base) {
    return std::nullopt;
  }
  const std::size_t work = std::min(maximumWorkUnits, kMaximumGeometryQueryWork);
  constexpr std::size_t kMaximum = std::numeric_limits<std::size_t>::max();
  if (commands_.size() > kMaximum - work) {
    return std::nullopt;
  }
  const std::size_t maximumSamples = commands_.size() + work;
  if (maximumSamples > kMaximum / 2u) {
    return std::nullopt;
  }
  const std::size_t maximumSampleCapacity = std::max<std::size_t>(8u, maximumSamples * 2u);
  if (maximumSampleCapacity > (kMaximum - *base) / sizeof(MeasuredPath::ArcSample)) {
    return std::nullopt;
  }
  const std::size_t bytes = *base + maximumSampleCapacity * sizeof(MeasuredPath::ArcSample);
  return bytes <= kMaximumMeasuredPathRetainedBytes ? std::optional(bytes) : std::nullopt;
}

std::size_t Path::measurementWorkLimitForRetainedBytes(std::size_t maximumBytes) const {
  std::size_t low = 0;
  std::size_t high = kMaximumGeometryQueryWork;
  while (low < high) {
    const std::size_t middle = low + (high - low + 1u) / 2u;
    const auto bytes = measurementRetainedBytesUpperBound(middle);
    if (bytes && *bytes <= maximumBytes) {
      low = middle;
    } else {
      high = middle - 1u;
    }
  }
  return low;
}

double Path::pathLength() const {
  return measure().pathLength();
}

Path::MeasuredPath Path::measure() const {
  return measure(kMaximumGeometryQueryWork);
}

Path::MeasuredPath Path::measure(std::size_t maximumWorkUnits) const {
  MeasuredPath result;
  GeometryQueryWorkBudget workBudget(maximumWorkUnits);

  if (!measurementBaseRetainedBytes().has_value()) {
    InvalidateMeasurement(result.valid_, result.totalLength_, result.segments_, result.arcSamples_);
    return result;
  }
  result.segments_.reserve(commands_.size());
  const auto baseRetainedBytes = result.retainedBytes();
  if (!baseRetainedBytes.has_value() || *baseRetainedBytes > kMaximumMeasuredPathRetainedBytes) {
    InvalidateMeasurement(result.valid_, result.totalLength_, result.segments_, result.arcSamples_);
    return result;
  }

  const auto addLine = [&](const Vector2d& start, const Vector2d& end, bool connectedToPrevious) {
    AppendMeasuredLine(result.segments_, MeasuredPath::SegmentType::Line, result.totalLength_,
                       result.valid_, start, end, connectedToPrevious);
  };

  const auto addCubic = [&](const std::array<Vector2d, 4>& cubicPoints, bool connectedToPrevious) {
    const auto retainedBytes = [&]() { return result.retainedBytes(); };
    AppendMeasuredCubic(result.segments_, result.arcSamples_, MeasuredPath::SegmentType::Cubic,
                        result.totalLength_, result.valid_, workBudget, cubicPoints,
                        connectedToPrevious, retainedBytes);
  };

  MeasureCommands(commands_, points_, workBudget, result.endpoint_, result.valid_, addLine,
                  addCubic);

  result.measurementWorkUnits_ = workBudget.consumed();
  if (!result.valid_) {
    InvalidateMeasurement(result.valid_, result.totalLength_, result.segments_, result.arcSamples_);
  }

  return result;
}

Path::PointOnPath Path::pointAtArcLength(double distance) const {
  return measure().pointAtArcLength(distance);
}

std::optional<std::size_t> Path::commandIndexAtArcLength(double distance) const {
  if (commands_.empty() || !std::isfinite(distance)) {
    return std::nullopt;
  }
  const MeasuredPath measured = measure();
  if (!measured.valid()) {
    return std::nullopt;
  }
  const double target = std::clamp(distance, 0.0, measured.pathLength());
  // Every command except MoveTo has one measured segment.
  double end = 0.0;
  std::size_t segmentIndex = 0;
  for (std::size_t i = 0; i < commands_.size(); ++i) {
    if (commands_[i].verb != Verb::MoveTo) {
      end = measured.segments_[segmentIndex++].endLength;
    }
    if (end >= target) {
      return i;
    }
  }
  UTILS_UNREACHABLE();
}

std::vector<double> Path::MeasuredPath::segmentEndDistances() const {
  std::vector<double> result;
  result.reserve(segments_.size());
  for (const auto& segment : segments_) {
    result.push_back(segment.endLength);
  }
  return result;
}

std::optional<std::size_t> Path::MeasuredPath::segmentIndexAtArcLength(
    double& distance, BoundarySide boundarySide) const {
  auto it = std::lower_bound(
      segments_.begin(), segments_.end(), distance,
      [](const Segment& segment, double target) { return segment.endLength < target; });
  if (it == segments_.end()) {
    return std::nullopt;
  }

  const std::size_t incomingIndex = static_cast<std::size_t>(std::distance(segments_.begin(), it));
  if (boundarySide == BoundarySide::Outgoing && distance == it->endLength) {
    return outgoingSegmentIndexAtBoundary(incomingIndex, distance);
  }
  return incomingIndex;
}

std::optional<std::size_t> Path::MeasuredPath::outgoingSegmentIndexAtBoundary(
    std::size_t incomingIndex, double& distance) const {
  const Segment& incoming = segments_[incomingIndex];
  const Vector2d boundaryPoint =
      incoming.type == SegmentType::Line ? incoming.points[1] : incoming.points[3];
  std::size_t nextIndex = incomingIndex + 1u;
  constexpr std::size_t kMaximumZeroLengthBoundaryScan = 64u;
  for (std::size_t visited = 0; visited < kMaximumZeroLengthBoundaryScan; ++visited, ++nextIndex) {
    if (nextIndex >= segments_.size()) {
      return incomingIndex;
    }
    const Segment& next = segments_[nextIndex];
    if (!next.connectedToPrevious || next.startLength != distance ||
        boundaryPoint != next.points[0]) {
      return incomingIndex;
    }
    if (next.endLength > next.startLength) {
      distance = next.startLength;
      return nextIndex;
    }
  }
  return std::nullopt;
}

Path::PointOnPath Path::MeasuredPath::pointAtArcLength(double distance,
                                                       BoundarySide boundarySide) const {
  if (!valid_ || !std::isfinite(distance) || distance < 0.0) {
    return {{}, {}, 0.0, false};
  }
  if (segments_.empty()) {
    return {endpoint_, {}, 0.0, false};
  }
  if (distance > totalLength_) {
    return {endpoint_, {}, 0.0, false};
  }
  const auto segmentIndex = segmentIndexAtArcLength(distance, boundarySide);
  if (!segmentIndex) {
    return {endpoint_, {}, 0.0, false};
  }
  const Segment& segment = segments_[*segmentIndex];

  const double segmentLength = segment.endLength - segment.startLength;
  const double remaining = distance - segment.startLength;
  if (segment.type == SegmentType::Line) {
    return PointOnMeasuredLine(segment, remaining, segmentLength);
  }
  if (distance == segment.endLength) {
    // Global-to-local subtraction can round beyond the last retained sample.
    const Vector2d tangent = evalMeasuredCubicTangent(segment.points, 1.0);
    return {segment.points[3], tangent, std::atan2(tangent.y, tangent.x), true};
  }
  return PointOnMeasuredCubic(segment, arcSamples_, remaining, endpoint_);
}

Vector2d Path::pointAt(size_t index, double t) const {
  assert(index < commands_.size() && "index out of range");
  assert(t >= 0.0 && t <= 1.0 && "t out of range");

  const Command& cmd = commands_.at(index);

  switch (cmd.verb) {
    case Verb::MoveTo: return points_[cmd.pointIndex];

    case Verb::LineTo: [[fallthrough]];
    case Verb::ClosePath: {
      const Vector2d start = startPointOfCommand(commands_, points_, index);
      const double rev_t = 1.0 - t;
      return rev_t * start + t * points_[cmd.pointIndex];
    }

    case Verb::QuadTo: {
      const Vector2d start = startPointOfCommand(commands_, points_, index);
      const double rev_t = 1.0 - t;
      return rev_t * rev_t * start                        // (1 - t)^2 * P0
             + 2.0 * rev_t * t * points_[cmd.pointIndex]  // 2(1 - t)t * P1
             + t * t * points_[cmd.pointIndex + 1];       // t^2 * P2
    }

    case Verb::CurveTo: {
      const Vector2d start = startPointOfCommand(commands_, points_, index);
      const double rev_t = 1.0 - t;
      return rev_t * rev_t * rev_t * start                        // (1 - t)^3 * P0
             + 3.0 * t * rev_t * rev_t * points_[cmd.pointIndex]  // 3t(1 - t)^2 * P1
             + 3.0 * t * t * rev_t * points_[cmd.pointIndex + 1]  // 3t^2(1 - t) * P2
             + t * t * t * points_[cmd.pointIndex + 2];           // t^3 * P3
    }
  }

  UTILS_UNREACHABLE();  // LCOV_EXCL_LINE
}

Vector2d Path::tangentAt(size_t index, double t) const {
  assert(index < commands_.size() && "index out of range");
  assert(t >= 0.0 && t <= 1.0 && "t out of range");

  const Command& cmd = commands_.at(index);

  switch (cmd.verb) {
    case Verb::MoveTo:
      if (index + 1 < commands_.size()) {
        return tangentAt(index + 1, 0.0);
      } else {
        return Vector2d::Zero();
      }

    case Verb::LineTo: [[fallthrough]];
    case Verb::ClosePath:
      return points_[cmd.pointIndex] - startPointOfCommand(commands_, points_, index);

    case Verb::QuadTo: {
      const Vector2d start = startPointOfCommand(commands_, points_, index);
      const double rev_t = 1.0 - t;

      // Derivative of quadratic Bézier: 2[(1-t)(P1 - P0) + t(P2 - P1)]
      const Vector2d p_1_0 = points_[cmd.pointIndex] - start;
      const Vector2d p_2_1 = points_[cmd.pointIndex + 1] - points_[cmd.pointIndex];

      Vector2d derivative = 2.0 * (rev_t * p_1_0 + t * p_2_1);

      if (NearZero(derivative.lengthSquared())) {
        // Degenerate: control point coincides with an endpoint.
        derivative = points_[cmd.pointIndex + 1] - start;
      }
      return derivative;
    }

    case Verb::CurveTo: {
      const Vector2d start = startPointOfCommand(commands_, points_, index);
      const double rev_t = 1.0 - t;

      // Derivative of cubic Bézier:
      // 3[(1-t)^2 (P1 - P0) + 2(1-t)t(P2 - P1) + t^2(P3 - P2)]
      const Vector2d p_1_0 = points_[cmd.pointIndex] - start;
      const Vector2d p_2_1 = points_[cmd.pointIndex + 1] - points_[cmd.pointIndex];
      const Vector2d p_3_2 = points_[cmd.pointIndex + 2] - points_[cmd.pointIndex + 1];

      const Vector2d derivative = 3.0 * (rev_t * rev_t * p_1_0      // (1 - t)^2 * (P1 - P0)
                                         + 2.0 * t * rev_t * p_2_1  // 2t(1-t) * (P2 - P1)
                                         + t * t * p_3_2            // t^2 * (P3 - P2)
                                        );

      if (NearZero(derivative.lengthSquared())) {
        // First derivative is zero - degenerate curve with coincident control points.
        // Adjust t slightly and retry.
        double adjustedT = t;
        if (NearEquals(t, 0.0, 0.000001)) {
          adjustedT = 0.01;
        } else if (NearEquals(t, 1.0, 0.000001)) {
          adjustedT = 0.99;
        } else {
          return derivative;
        }

        return tangentAt(index, adjustedT);
      } else {
        return derivative;
      }
    }
  }

  UTILS_UNREACHABLE();  // LCOV_EXCL_LINE
}

Vector2d Path::normalAt(size_t index, double t) const {
  const Vector2d tangent = tangentAt(index, t);
  return Vector2d(-tangent.y, tangent.x);
}

namespace {

/**
 * Expand a bounding box to account for miter join extensions at a path vertex.
 *
 * @param box Bounding box to expand.
 * @param currentPoint The join vertex.
 * @param tangent0 Tangent vector at the end of the incoming segment (un-normalized).
 * @param tangent1 Tangent vector at the start of the outgoing segment (un-normalized).
 * @param strokeWidth Width of the stroke.
 * @param miterLimit Miter limit.
 */
void ComputeMiter(Box2d& box, const Vector2d& currentPoint, const Vector2d& tangent0,
                  const Vector2d& tangent1, double strokeWidth, double miterLimit) {
  const double intersectionAngle = tangent0.angleWith(-tangent1);

  // If we're under the miter limit, the miter applies. However, don't apply it if the tangents are
  // colinear, since it would not apply in a consistent direction.
  const double miterLength = strokeWidth / std::sin(intersectionAngle * 0.5);
  if (miterLength < miterLimit && !NearEquals(intersectionAngle, MathConstants<double>::kPi)) {
    // We haven't exceeded the miter limit, compute the extrema.
    const double jointAngle = (tangent0 - tangent1).angle();
    box.addPoint(currentPoint + miterLength * Vector2d(std::cos(jointAngle), std::sin(jointAngle)));
  }
}

}  // namespace

Box2d Path::strokeMiterBounds(double strokeWidth, double miterLimit) const {
  UTILS_RELEASE_ASSERT(!empty());
  assert(strokeWidth > 0.0);
  assert(miterLimit >= 0.0);

  Box2d box = Box2d::CreateEmpty(points_.front());
  Vector2d current;

  constexpr size_t kNPos = ~size_t(0);
  size_t lastIndex = kNPos;
  size_t lastMoveToIndex = kNPos;

  for (size_t i = 0; i < commands_.size(); ++i) {
    const Command& cmd = commands_[i];

    switch (cmd.verb) {
      case Verb::MoveTo: {
        current = points_[cmd.pointIndex];
        box.addPoint(current);

        lastIndex = kNPos;
        lastMoveToIndex = i;
        break;
      }
      case Verb::ClosePath: {
        if (lastIndex != kNPos) {
          // For ClosePath, start with a standard line segment.
          const Vector2d lastTangent = tangentAt(lastIndex, 1.0);
          const Vector2d tangent = tangentAt(i, 0.0);

          ComputeMiter(box, current, lastTangent, tangent, strokeWidth, miterLimit);
          current = points_[cmd.pointIndex];

          // Then "join" it to the first segment of the subpath.
          const Vector2d joinTangent = tangentAt(lastMoveToIndex, 0.0);
          ComputeMiter(box, current, tangent, joinTangent, strokeWidth, miterLimit);
        }

        lastIndex = kNPos;
        break;
      }
      case Verb::LineTo: {
        if (lastIndex != kNPos) {
          const Vector2d lastTangent = tangentAt(lastIndex, 1.0);
          const Vector2d tangent = tangentAt(i, 0.0);

          ComputeMiter(box, current, lastTangent, tangent, strokeWidth, miterLimit);
        }

        current = points_[cmd.pointIndex];
        box.addPoint(current);
        lastIndex = i;
        break;
      }
      case Verb::QuadTo: {
        if (lastIndex != kNPos) {
          const Vector2d lastTangent = tangentAt(lastIndex, 1.0);
          const Vector2d tangent = tangentAt(i, 0.0);

          ComputeMiter(box, current, lastTangent, tangent, strokeWidth, miterLimit);
        }

        current = points_[cmd.pointIndex + 1];
        box.addPoint(current);
        lastIndex = i;
        break;
      }
      case Verb::CurveTo: {
        if (lastIndex != kNPos) {
          const Vector2d lastTangent = tangentAt(lastIndex, 1.0);
          const Vector2d tangent = tangentAt(i, 0.0);

          ComputeMiter(box, current, lastTangent, tangent, strokeWidth, miterLimit);
        }

        current = points_[cmd.pointIndex + 2];
        box.addPoint(current);
        lastIndex = i;
        break;
      }
    }
  }

  return box;
}

namespace {

// ---- Hit-testing helpers ----

constexpr double kHitTestTolerance = 0.001;
/// Distance from point \p p to the line segment (a, b).
double DistanceFromPointToLine(const Vector2d& p, const Vector2d& a, const Vector2d& b) {
  const Vector2d ab = b - a;
  const Vector2d ap = p - a;
  const double abLenSq = ab.lengthSquared();
  if (NearZero(abLenSq)) {
    return ap.length();
  }
  const double t = Clamp(ap.dot(ab) / abLenSq, 0.0, 1.0);
  return (p - (a + t * ab)).length();
}

/// True when both control points are close to the chord from p0 to p3.
bool IsCurveFlatEnough(const Vector2d& p0, const Vector2d& p1, const Vector2d& p2,
                       const Vector2d& p3, double tolerance) {
  return DistanceFromPointToLine(p1, p0, p3) <= tolerance &&
         DistanceFromPointToLine(p2, p0, p3) <= tolerance;
}

/// Winding-number contribution of a single line segment for a test point.
int WindingNumberContribution(const Vector2d& p0, const Vector2d& p1, const Vector2d& point) {
  if (p0.y <= point.y) {
    if (p1.y > point.y && ((p1 - p0).cross(point - p0)) > 0) {
      return 1;
    }
  } else {
    if (p1.y <= point.y && ((p1 - p0).cross(point - p0)) < 0) {
      return -1;
    }
  }
  return 0;
}

/// Conservative control-hull bounds for rejecting a query before subdividing a cubic.
std::optional<Box2d> CubicQueryBounds(const Vector2d& point,
                                      const std::array<Vector2d, 4>& controls,
                                      double padding = 0.0) {
  if (!IsFiniteVector(point) || !std::isfinite(padding) || padding < 0.0) {
    return std::nullopt;
  }
  Box2d bounds = Box2d::CreateEmpty(controls[0]);
  for (const Vector2d& control : controls) {
    if (!IsFiniteVector(control)) {
      return std::nullopt;
    }
    bounds.addPoint(control);
  }
  bounds = bounds.inflatedBy(padding);
  // Round outwards so inflation cannot discard a point at the tolerance boundary.
  constexpr double kInfinity = std::numeric_limits<double>::infinity();
  bounds.topLeft.x = std::nextafter(bounds.topLeft.x, -kInfinity);
  bounds.topLeft.y = std::nextafter(bounds.topLeft.y, -kInfinity);
  bounds.bottomRight.x = std::nextafter(bounds.bottomRight.x, kInfinity);
  bounds.bottomRight.y = std::nextafter(bounds.bottomRight.y, kInfinity);
  return bounds;
}

/// Recursive winding-number contribution for a cubic Bezier curve.
std::optional<int> WindingNumberContributionCurve(const Vector2d& p0, const Vector2d& p1,
                                                  const Vector2d& p2, const Vector2d& p3,
                                                  const Vector2d& point, double tolerance,
                                                  GeometryQueryWorkBudget& workBudget,
                                                  int depth = 0) {
  if (!workBudget.consume()) {
    return std::nullopt;
  }

  // The positive-x winding ray cannot meet a curve outside its control hull's y-range,
  // or a curve wholly to its left. Curves to the right can still contribute winding.
  if (const auto bounds = CubicQueryBounds(point, {p0, p1, p2, p3});
      bounds && (point.y < bounds->topLeft.y || point.y > bounds->bottomRight.y ||
                 point.x > bounds->bottomRight.x)) {
    return 0;
  }

  if (IsCurveFlatEnough(p0, p1, p2, p3, tolerance)) {
    return WindingNumberContribution(p0, p3, point);
  }
  if (depth >= Path::kMaximumHitTestSubdivisionDepth) {
    return std::nullopt;
  }

  const Vector2d p01 = (p0 + p1) * 0.5;
  const Vector2d p12 = (p1 + p2) * 0.5;
  const Vector2d p23 = (p2 + p3) * 0.5;
  const Vector2d p012 = (p01 + p12) * 0.5;
  const Vector2d p123 = (p12 + p23) * 0.5;
  const Vector2d p0123 = (p012 + p123) * 0.5;

  const auto left =
      WindingNumberContributionCurve(p0, p01, p012, p0123, point, tolerance, workBudget, depth + 1);
  if (!left.has_value()) {
    return std::nullopt;
  }
  const auto right =
      WindingNumberContributionCurve(p0123, p123, p23, p3, point, tolerance, workBudget, depth + 1);
  if (!right.has_value()) {
    return std::nullopt;
  }
  return *left + *right;
}

/// Recursive check whether a point is within \p tolerance of a cubic Bezier.
std::optional<bool> IsPointOnCubicBezier(const Vector2d& point, const Vector2d& p0,
                                         const Vector2d& p1, const Vector2d& p2, const Vector2d& p3,
                                         double tolerance, GeometryQueryWorkBudget& workBudget,
                                         int depth = 0) {
  if (!workBudget.consume()) {
    return std::nullopt;
  }

  if (const auto bounds = CubicQueryBounds(point, {p0, p1, p2, p3}, tolerance);
      bounds && !bounds->contains(point)) {
    return false;
  }

  if (IsCurveFlatEnough(p0, p1, p2, p3, tolerance)) {
    return DistanceFromPointToLine(point, p0, p3) <= tolerance;
  }
  if (depth >= Path::kMaximumHitTestSubdivisionDepth) {
    return std::nullopt;
  }

  const Vector2d p01 = (p0 + p1) * 0.5;
  const Vector2d p12 = (p1 + p2) * 0.5;
  const Vector2d p23 = (p2 + p3) * 0.5;
  const Vector2d p012 = (p01 + p12) * 0.5;
  const Vector2d p123 = (p12 + p23) * 0.5;
  const Vector2d p0123 = (p012 + p123) * 0.5;

  const auto left =
      IsPointOnCubicBezier(point, p0, p01, p012, p0123, tolerance, workBudget, depth + 1);
  if (!left.has_value() || *left) {
    return left;
  }
  return IsPointOnCubicBezier(point, p0123, p123, p23, p3, tolerance, workBudget, depth + 1);
}

enum class PathHitResult : uint8_t { Continue, Hit, Rejected };

struct InsidePathResult {
  int windingNumber = 0;
  bool boundaryHit = false;
  bool valid = true;
};

PathHitResult AccumulateInsideLine(const Vector2d& point, const Vector2d& start,
                                   const Vector2d& end, double tolerance, int& windingNumber) {
  if (DistanceFromPointToLine(point, start, end) <= tolerance) {
    return PathHitResult::Hit;
  }
  windingNumber += WindingNumberContribution(start, end, point);
  return PathHitResult::Continue;
}

PathHitResult AccumulateInsideCubic(const Vector2d& point, const Vector2d& start,
                                    const Vector2d& c1, const Vector2d& c2, const Vector2d& end,
                                    double boundaryTolerance, double windingTolerance,
                                    int& windingNumber, GeometryQueryWorkBudget& workBudget) {
  const auto isOnCurve =
      IsPointOnCubicBezier(point, start, c1, c2, end, boundaryTolerance, workBudget);
  if (!isOnCurve.has_value()) {
    return PathHitResult::Rejected;
  }
  if (*isOnCurve) {
    return PathHitResult::Hit;
  }
  const auto contribution =
      WindingNumberContributionCurve(start, c1, c2, end, point, windingTolerance, workBudget);
  if (!contribution.has_value()) {
    return PathHitResult::Rejected;
  }
  windingNumber += *contribution;
  return PathHitResult::Continue;
}

PathHitResult AccumulateInsideCommand(const Path::Command& command,
                                      std::span<const Vector2d> points, const Vector2d& point,
                                      double boundaryTolerance, double windingTolerance,
                                      Vector2d& currentPoint, Vector2d& subpathStart,
                                      int& windingNumber, GeometryQueryWorkBudget& workBudget) {
  switch (command.verb) {
    case Path::Verb::MoveTo:
      currentPoint = points[command.pointIndex];
      subpathStart = currentPoint;
      return PathHitResult::Continue;
    case Path::Verb::LineTo: {
      const Vector2d& end = points[command.pointIndex];
      const PathHitResult result =
          AccumulateInsideLine(point, currentPoint, end, boundaryTolerance, windingNumber);
      currentPoint = end;
      return result;
    }
    case Path::Verb::QuadTo: {
      const Vector2d& control = points[command.pointIndex];
      const Vector2d& end = points[command.pointIndex + 1];
      const Vector2d c1 = currentPoint + (control - currentPoint) * (2.0 / 3.0);
      const Vector2d c2 = end + (control - end) * (2.0 / 3.0);
      const PathHitResult result =
          AccumulateInsideCubic(point, currentPoint, c1, c2, end, boundaryTolerance,
                                windingTolerance, windingNumber, workBudget);
      currentPoint = end;
      return result;
    }
    case Path::Verb::CurveTo: {
      const Vector2d& c1 = points[command.pointIndex];
      const Vector2d& c2 = points[command.pointIndex + 1];
      const Vector2d& end = points[command.pointIndex + 2];
      const PathHitResult result =
          AccumulateInsideCubic(point, currentPoint, c1, c2, end, boundaryTolerance,
                                windingTolerance, windingNumber, workBudget);
      currentPoint = end;
      return result;
    }
    case Path::Verb::ClosePath: {
      const PathHitResult result =
          AccumulateInsideLine(point, currentPoint, subpathStart, boundaryTolerance, windingNumber);
      currentPoint = subpathStart;
      return result;
    }
  }
  UTILS_UNREACHABLE();
}

/// Accumulates the winding number of \p point around the fill area of a path, closing each open
/// subpath with a line back to its start as filling does.
///
/// A point within \p boundaryTolerance of an edge, the implicit closing lines included, is a
/// boundary hit. Curves are flattened to \p windingTolerance for winding: a point farther than that
/// from a curve lies on the same side of the flattened curve as of the curve itself.
InsidePathResult AccumulateInsidePath(std::span<const Path::Command> commands,
                                      std::span<const Vector2d> points, const Vector2d& point,
                                      double boundaryTolerance, double windingTolerance) {
  GeometryQueryWorkBudget workBudget;
  InsidePathResult result;
  Vector2d currentPoint;
  Vector2d subpathStart;
  bool subpathOpen = false;
  const auto record = [&result](PathHitResult commandResult) {
    if (commandResult == PathHitResult::Hit) {
      result.boundaryHit = true;
    } else if (commandResult == PathHitResult::Rejected) {
      result.valid = false;
    }
    return commandResult == PathHitResult::Continue;
  };
  const auto closeOpenSubpath = [&]() {
    return !subpathOpen || record(AccumulateInsideLine(point, currentPoint, subpathStart,
                                                       boundaryTolerance, result.windingNumber));
  };
  for (const Path::Command& command : commands) {
    if (!workBudget.consume()) {
      result.valid = false;
      return result;
    }
    if (command.verb == Path::Verb::MoveTo && !closeOpenSubpath()) {
      return result;
    }
    if (!record(AccumulateInsideCommand(command, points, point, boundaryTolerance, windingTolerance,
                                        currentPoint, subpathStart, result.windingNumber,
                                        workBudget))) {
      return result;
    }
    subpathOpen = command.verb != Path::Verb::MoveTo && command.verb != Path::Verb::ClosePath;
  }
  closeOpenSubpath();
  return result;
}

PathHitResult HitTestCubic(const Vector2d& point, const Vector2d& start, const Vector2d& c1,
                           const Vector2d& c2, const Vector2d& end, double tolerance,
                           GeometryQueryWorkBudget& workBudget) {
  const auto isOnCurve = IsPointOnCubicBezier(point, start, c1, c2, end, tolerance, workBudget);
  if (!isOnCurve.has_value()) {
    return PathHitResult::Rejected;
  }
  return *isOnCurve ? PathHitResult::Hit : PathHitResult::Continue;
}

PathHitResult HitTestStrokeCommand(const Path::Command& command, std::span<const Vector2d> points,
                                   const Vector2d& point, double tolerance, Vector2d& currentPoint,
                                   Vector2d& subpathStart, GeometryQueryWorkBudget& workBudget) {
  switch (command.verb) {
    case Path::Verb::MoveTo:
      currentPoint = points[command.pointIndex];
      subpathStart = currentPoint;
      return PathHitResult::Continue;
    case Path::Verb::LineTo: {
      const Vector2d& end = points[command.pointIndex];
      const bool hit = DistanceFromPointToLine(point, currentPoint, end) <= tolerance;
      currentPoint = end;
      return hit ? PathHitResult::Hit : PathHitResult::Continue;
    }
    case Path::Verb::QuadTo: {
      const Vector2d& control = points[command.pointIndex];
      const Vector2d& end = points[command.pointIndex + 1];
      const Vector2d c1 = currentPoint + (control - currentPoint) * (2.0 / 3.0);
      const Vector2d c2 = end + (control - end) * (2.0 / 3.0);
      const PathHitResult result =
          HitTestCubic(point, currentPoint, c1, c2, end, tolerance, workBudget);
      currentPoint = end;
      return result;
    }
    case Path::Verb::CurveTo: {
      const Vector2d& c1 = points[command.pointIndex];
      const Vector2d& c2 = points[command.pointIndex + 1];
      const Vector2d& end = points[command.pointIndex + 2];
      const PathHitResult result =
          HitTestCubic(point, currentPoint, c1, c2, end, tolerance, workBudget);
      currentPoint = end;
      return result;
    }
    case Path::Verb::ClosePath: {
      const bool hit = DistanceFromPointToLine(point, currentPoint, subpathStart) <= tolerance;
      currentPoint = subpathStart;
      return hit ? PathHitResult::Hit : PathHitResult::Continue;
    }
  }
  UTILS_UNREACHABLE();
}

PathHitResult HitTestPathStroke(std::span<const Path::Command> commands,
                                std::span<const Vector2d> points, const Vector2d& point,
                                double tolerance) {
  GeometryQueryWorkBudget workBudget;
  Vector2d currentPoint;
  Vector2d subpathStart;
  for (const Path::Command& command : commands) {
    if (!workBudget.consume()) {
      return PathHitResult::Rejected;
    }
    const PathHitResult result = HitTestStrokeCommand(command, points, point, tolerance,
                                                      currentPoint, subpathStart, workBudget);
    if (result != PathHitResult::Continue) {
      return result;
    }
  }
  return PathHitResult::Continue;
}

}  // namespace

namespace {

bool IsInsideWithTolerances(std::span<const Path::Command> commands,
                            std::span<const Vector2d> points, const Vector2d& point,
                            FillRule fillRule, double boundaryTolerance, double windingTolerance) {
  const InsidePathResult result =
      AccumulateInsidePath(commands, points, point, boundaryTolerance, windingTolerance);
  if (!result.valid) {
    return false;
  }
  if (result.boundaryHit) {
    return true;
  }
  switch (fillRule) {
    case FillRule::NonZero: return result.windingNumber != 0;
    case FillRule::EvenOdd: return (result.windingNumber % 2) != 0;
  }
  UTILS_UNREACHABLE();  // LCOV_EXCL_LINE
}

}  // namespace

bool Path::isInside(const Vector2d& point, FillRule fillRule) const {
  constexpr double kIsInsideTolerance = 0.1;
  return IsInsideWithTolerances(commands_, points_, point, fillRule, kIsInsideTolerance,
                                kHitTestTolerance);
}

bool Path::isInside(const Vector2d& point, FillRule fillRule, double boundaryTolerance) const {
  if (!std::isfinite(boundaryTolerance) || boundaryTolerance < 0.0) {
    return false;
  }
  // A point farther than the boundary tolerance from a curve is on the same side of any chord
  // within that tolerance, so flattening to it keeps the winding exact for every point that is not
  // a boundary hit, and the flatness target scales with the tolerance the caller chose.
  const double windingTolerance = boundaryTolerance > 0.0 ? boundaryTolerance : kHitTestTolerance;
  return IsInsideWithTolerances(commands_, points_, point, fillRule, boundaryTolerance,
                                windingTolerance);
}

bool Path::isOnPath(const Vector2d& point, double maximumDistance) const {
  return HitTestPathStroke(commands_, points_, point, maximumDistance) == PathHitResult::Hit;
}

namespace {

/**
 * Interpolate two tangent vectors to find the orientation at a joint.
 *
 * If the tangents are not opposite, returns the normalized sum (the halfway direction). If one of
 * them is zero, this is the direction of the other one.
 * If the tangents are opposite (a cusp), there are two halfway directions, and SVG 2 section 13.7.4
 * does not say which one to use. Returns \p prevTangent turned by -90 degrees.
 */
Vector2d InterpolateTangents(const Vector2d& prevTangent, const Vector2d& nextTangent) {
  const Vector2d sum = prevTangent + nextTangent;

  if (!NearZero(sum.lengthSquared())) {
    return sum.normalize();
  }

  // This is the choice of Chrome and of the web-platform-tests case markers-orient-002.
  return Vector2d(prevTangent.y, -prevTangent.x).normalize();
}

/// Compute the tangent at the start (t=0) of command \p i.
Vector2d tangentAtStart(const std::vector<Path::Command>& commands,
                        const std::vector<Vector2d>& points, size_t i) {
  const auto& cmd = commands[i];
  const Vector2d start = startPointOfCommand(commands, points, i);

  switch (cmd.verb) {
    case Path::Verb::MoveTo:
      // Tangent of a MoveTo is the tangent at the start of the next command.
      if (i + 1 < commands.size()) {
        return tangentAtStart(commands, points, i + 1);
      }
      return Vector2d::Zero();

    case Path::Verb::LineTo: return points[cmd.pointIndex] - start;

    case Path::Verb::QuadTo: {
      // Derivative of quadratic at t=0: 2*(P1 - P0).
      Vector2d tangent = 2.0 * (points[cmd.pointIndex] - start);
      if (NearZero(tangent.lengthSquared())) {
        // Degenerate: control == start, use (end - start).
        tangent = points[cmd.pointIndex + 1] - start;
      }
      return tangent;
    }

    case Path::Verb::CurveTo: {
      // Derivative of cubic at t=0: 3*(P1 - P0).
      Vector2d tangent = 3.0 * (points[cmd.pointIndex] - start);
      if (NearZero(tangent.lengthSquared())) {
        // Degenerate: c1 == start, try c2.
        tangent = 3.0 * (points[cmd.pointIndex + 1] - start);
        if (NearZero(tangent.lengthSquared())) {
          tangent = points[cmd.pointIndex + 2] - start;
        }
      }
      return tangent;
    }

    case Path::Verb::ClosePath: {
      // ClosePath is a line from current point back to the subpath start.
      return endPointOfCommand(commands, points, i) - start;
    }
  }
  return Vector2d::Zero();
}

/// Compute the tangent at the end (t=1) of command \p i.
Vector2d tangentAtEnd(const std::vector<Path::Command>& commands,
                      const std::vector<Vector2d>& points, size_t i) {
  const auto& cmd = commands[i];
  const Vector2d start = startPointOfCommand(commands, points, i);

  switch (cmd.verb) {
    case Path::Verb::MoveTo:
      if (i + 1 < commands.size()) {
        return tangentAtStart(commands, points, i + 1);
      }
      return Vector2d::Zero();

    case Path::Verb::LineTo: return points[cmd.pointIndex] - start;

    case Path::Verb::QuadTo: {
      // Derivative of quadratic at t=1: 2*(P2 - P1).
      Vector2d tangent = 2.0 * (points[cmd.pointIndex + 1] - points[cmd.pointIndex]);
      if (NearZero(tangent.lengthSquared())) {
        tangent = points[cmd.pointIndex + 1] - start;
      }
      return tangent;
    }

    case Path::Verb::CurveTo: {
      // Derivative of cubic at t=1: 3*(P3 - P2).
      Vector2d tangent = 3.0 * (points[cmd.pointIndex + 2] - points[cmd.pointIndex + 1]);
      if (NearZero(tangent.lengthSquared())) {
        tangent = 3.0 * (points[cmd.pointIndex + 2] - points[cmd.pointIndex]);
        if (NearZero(tangent.lengthSquared())) {
          tangent = points[cmd.pointIndex + 2] - start;
        }
      }
      return tangent;
    }

    case Path::Verb::ClosePath: {
      return endPointOfCommand(commands, points, i) - start;
    }
  }
  return Vector2d::Zero();
}

/// Unit direction of \p tangent, or zero when \p tangent is zero or not representable.
Vector2d unitDirection(const Vector2d& tangent) {
  const double len = std::hypot(tangent.x, tangent.y);
  if (!(len > 0.0) || !std::isfinite(len)) {
    return Vector2d::Zero();
  }
  const Vector2d unit(tangent.x / len, tangent.y / len);
  return std::isfinite(unit.x) && std::isfinite(unit.y) ? unit : Vector2d::Zero();
}

/// Directions at the start and the end of a path segment.
struct SegmentDirections {
  Vector2d start;
  Vector2d end;
};

/// Computes the directions of path segments by the rules of SVG 2 section 9.4. Visit every segment
/// once, in order. All searches together visit each command once more.
class SegmentDirectionWalk {
public:
  SegmentDirectionWalk(const std::vector<Path::Command>& commands,
                       const std::vector<Vector2d>& points)
      : commands_(commands), points_(points) {}

  /// Directions of the segment that command \p i draws, which is not a MoveTo.
  SegmentDirections visit(size_t i) {
    const Vector2d start = unitDirection(tangentAtStart(commands_, points_, i));
    if (start != Vector2d::Zero()) {
      preceding_ = unitDirection(tangentAtEnd(commands_, points_, i));
      return {start, preceding_};
    }
    return zeroLengthAfter(i);
  }

  /// Directions of a segment without a length at or directly after command \p i, the last one
  /// visited.
  SegmentDirections zeroLengthAfter(size_t i) {
    // It starts in the direction of the closest segment with a length before it, and ends in the
    // direction of the closest one after it. If there is only one of them, both directions are the
    // same. The rules name the entire path, so other subpaths count too.
    const Vector2d following = followingDirection(i + 1);
    if (preceding_ == Vector2d::Zero() && following == Vector2d::Zero()) {
      // The entire path has no length, and points along the positive x-axis.
      return {Vector2d(1.0, 0.0), Vector2d(1.0, 0.0)};
    }
    return {preceding_ != Vector2d::Zero() ? preceding_ : following,
            following != Vector2d::Zero() ? following : preceding_};
  }

  /// Last vertex of an open subpath that ends with command \p i. If that is the MoveTo itself, the
  /// vertex takes the direction of the path at that distance: the start of the next segment with a
  /// length, or the end of the last one if none follows.
  Path::Vertex endOfOpenSubpath(size_t i, const Vector2d& previousEnd) {
    const bool isMoveTo = commands_[i].verb == Path::Verb::MoveTo;
    return {endPointOfCommand(commands_, points_, i),
            isMoveTo ? zeroLengthAfter(i).end : previousEnd};
  }

private:
  /// Start direction of the first segment with a length from command \p i on. Zero if there is
  /// none.
  Vector2d followingDirection(size_t i) {
    if (next_ <= i) {
      next_ = i;
      following_ = Vector2d::Zero();
    }
    for (; following_ == Vector2d::Zero() && next_ < commands_.size(); ++next_) {
      if (commands_[next_].verb != Path::Verb::MoveTo) {
        following_ = unitDirection(tangentAtStart(commands_, points_, next_));
      }
    }
    return following_;
  }

  const std::vector<Path::Command>& commands_;
  const std::vector<Vector2d>& points_;
  Vector2d preceding_;  ///< End direction of the last visited segment with a length.
  Vector2d following_;  ///< Start direction of the segment before \ref next_, if it has a length.
  size_t next_ = 0;     ///< Command where the forward search continues.
};

}  // namespace

std::vector<Path::Vertex> Path::vertices() const {
  std::vector<Vertex> result;
  std::optional<size_t> openPathCommand;
  bool justMoved = false;
  // Index in `result` of the current subpath's first vertex, and the start direction of its first
  // segment.
  size_t subpathStartVertex = 0;
  Vector2d subpathStartDirection;
  SegmentDirectionWalk directionWalk(commands_, points_);
  // End direction of the segment before the current command. Zero after a MoveTo.
  Vector2d previousEnd;

  bool wasInternal = false;
  for (size_t i = 0; i < commands_.size(); ++i) {
    const Command& command = commands_[i];

    // Each command places the vertex at the end of the command before it, unless that point is
    // internal. A ClosePath also places the last vertex of its subpath.
    const bool startIsInternal = wasInternal;
    wasInternal = command.isInternal;

    if (command.verb == Verb::MoveTo) {
      if (openPathCommand) {
        assert(i > 0);

        // Place a vertex at the end of the previous segment. For open subpaths, the orientation is
        // the direction of the line. Consecutive movetos have a vertex each (SVG 2 section 9.5.3).
        result.push_back(directionWalk.endOfOpenSubpath(i - 1, previousEnd));
      }

      openPathCommand = i;
      justMoved = true;
      subpathStartVertex = result.size();
      previousEnd = Vector2d::Zero();
      continue;
    }

    assert(i > 0);
    const SegmentDirections directions = directionWalk.visit(i);

    // Place a vertex at the start of the segment. The closing line of a ClosePath is a segment even
    // when it has zero length, so the end of the segment before it is a vertex of its own.
    if (justMoved) {
      // For an open subpath, the orientation is the direction of the first segment. A ClosePath
      // changes it below. A subpath that goes on after a ClosePath without a MoveTo in the path
      // data has no vertex here, because the last vertex of the closed subpath is at this point.
      subpathStartDirection = directions.start;
      if (!startIsInternal) {
        result.push_back(Vertex{startPointOfCommand(commands_, points_, i), directions.start});
      }
    } else if (!startIsInternal) {
      result.push_back(Vertex{endPointOfCommand(commands_, points_, i - 1),
                              InterpolateTangents(previousEnd, directions.start)});
    }
    justMoved = false;
    previousEnd = directions.end;

    if (command.verb == Verb::ClosePath) {
      assert(openPathCommand);

      // The first and last vertex of a closed subpath are the same point, and both are oriented
      // half way between the closing direction and the first direction (SVG 2 section 13.7.4).
      const Vector2d orientation = InterpolateTangents(directions.end, subpathStartDirection);
      if (!commands_[*openPathCommand].isInternal) {
        result[subpathStartVertex].orientation = orientation;
      }
      const Vector2d closePoint = endPointOfCommand(commands_, points_, i);
      result.push_back(Vertex{closePoint, orientation});

      // A repeated closepath closes a new subpath at the same point (SVG 2 section 9.3.4). Its only
      // segment has zero length, so its directions are those of a zero-length line after this one.
      const SegmentDirections repeated = directionWalk.zeroLengthAfter(i);
      result.insert(result.end(), command.repeatedCloses,
                    Vertex{closePoint, InterpolateTangents(repeated.end, repeated.start)});

      openPathCommand = std::nullopt;
    }
  }

  // If the last subpath was open, place the final vertex. The point of a path of one moveto alone
  // is both the first and the last vertex.
  if (openPathCommand) {
    result.insert(result.end(), commands_.size() == 1 ? 2 : 1,
                  directionWalk.endOfOpenSubpath(commands_.size() - 1, previousEnd));
  }

  return result;
}

namespace {

/// Helper: find the start point for a command at the given index.
/// The start point is the last point emitted by the previous command.
Vector2d findStartPoint(const std::vector<Path::Command>& commands,
                        const std::vector<Vector2d>& points, size_t cmdIndex) {
  if (cmdIndex == 0) {
    return points.empty() ? Vector2d() : points[0];
  }

  const auto& prevCmd = commands[cmdIndex - 1];
  const size_t prevPoints = Path::pointsPerVerb(prevCmd.verb);
  if (prevPoints == 0) {
    // ClosePath: scan backwards for the last MoveTo.
    for (size_t i = cmdIndex - 1; i < cmdIndex; --i) {
      if (commands[i].verb == Path::Verb::MoveTo) {
        return points[commands[i].pointIndex];
      }
    }
    return points.empty() ? Vector2d() : points[0];
  }
  return points[prevCmd.pointIndex + prevPoints - 1];
}

}  // namespace

Path Path::cubicToQuadratic(double tolerance) const {
  PathBuilder builder;

  for (size_t i = 0; i < commands_.size(); ++i) {
    const auto& cmd = commands_[i];
    switch (cmd.verb) {
      case Verb::MoveTo: builder.moveTo(points_[cmd.pointIndex]); break;

      case Verb::LineTo: builder.lineTo(points_[cmd.pointIndex]); break;

      case Verb::QuadTo:
        builder.quadTo(points_[cmd.pointIndex], points_[cmd.pointIndex + 1]);
        break;

      case Verb::CurveTo: {
        const Vector2d start = findStartPoint(commands_, points_, i);
        const Vector2d& c1 = points_[cmd.pointIndex];
        const Vector2d& c2 = points_[cmd.pointIndex + 1];
        const Vector2d& end = points_[cmd.pointIndex + 2];

        std::vector<Vector2d> quads;
        ApproximateCubicWithQuadratics(start, c1, c2, end, tolerance, quads);

        // quads contains pairs of (control, end) for each quadratic.
        for (size_t j = 0; j + 1 < quads.size(); j += 2) {
          builder.quadTo(quads[j], quads[j + 1]);
        }
        break;
      }

      case Verb::ClosePath: builder.closePath(); break;
    }
  }

  return builder.build();
}

Path Path::toMonotonic(MonotonicAxis axis) const {
  PathBuilder builder;

  // Select the per-axis extrema solvers. SplitQuadratic / SplitCubic operate on a
  // parameter `t` and are axis-agnostic, so only the extrema computation differs.
  const bool splitX = (axis == MonotonicAxis::X);
  const auto quadExtrema = [&](const Vector2d& p0, const Vector2d& p1, const Vector2d& p2) {
    return splitX ? QuadraticXExtrema(p0, p1, p2) : QuadraticYExtrema(p0, p1, p2);
  };
  const auto cubicExtrema = [&](const Vector2d& p0, const Vector2d& p1, const Vector2d& p2,
                                const Vector2d& p3) {
    return splitX ? CubicXExtrema(p0, p1, p2, p3) : CubicYExtrema(p0, p1, p2, p3);
  };

  for (size_t i = 0; i < commands_.size(); ++i) {
    const auto& cmd = commands_[i];
    switch (cmd.verb) {
      case Verb::MoveTo: builder.moveTo(points_[cmd.pointIndex]); break;

      case Verb::LineTo:
        // Lines are always monotonic.
        builder.lineTo(points_[cmd.pointIndex]);
        break;

      case Verb::QuadTo: {
        const Vector2d start = findStartPoint(commands_, points_, i);
        const Vector2d& control = points_[cmd.pointIndex];
        const Vector2d& end = points_[cmd.pointIndex + 1];

        auto extrema = quadExtrema(start, control, end);
        if (extrema.empty()) {
          // Already monotonic.
          builder.quadTo(control, end);
        } else {
          // Split at the extremum.
          auto [left, right] = SplitQuadratic(start, control, end, extrema[0]);
          builder.quadTo(left[1], left[2]);
          builder.quadTo(right[1], right[2]);
        }
        break;
      }

      case Verb::CurveTo: {
        const Vector2d start = findStartPoint(commands_, points_, i);
        const Vector2d& c1 = points_[cmd.pointIndex];
        const Vector2d& c2 = points_[cmd.pointIndex + 1];
        const Vector2d& end = points_[cmd.pointIndex + 2];

        auto extrema = cubicExtrema(start, c1, c2, end);
        if (extrema.empty()) {
          // Already monotonic.
          builder.curveTo(c1, c2, end);
        } else {
          // Collect split parameters, sorted.
          // Split the curve at each extremum. We need to adjust parameters for successive splits.
          std::vector<std::array<Vector2d, 4>> segments;
          std::array<Vector2d, 4> current = {start, c1, c2, end};

          // Split at each extremum, adjusting t values for the remaining portion.
          double prevT = 0.0;
          for (double t : extrema) {
            // Remap t to the remaining portion of the curve.
            double localT = (t - prevT) / (1.0 - prevT);
            localT = std::clamp(localT, 0.0, 1.0);

            auto [left, right] = SplitCubic(current[0], current[1], current[2], current[3], localT);
            segments.push_back(left);
            current = right;
            prevT = t;
          }
          segments.push_back(current);

          for (const auto& seg : segments) {
            builder.curveTo(seg[1], seg[2], seg[3]);
          }
        }
        break;
      }

      case Verb::ClosePath: builder.closePath(); break;
    }
  }

  return builder.build();
}

namespace {

/// The path data command letter of \p verb, with absolute coordinates.
char SVGCommandLetter(Path::Verb verb) {
  switch (verb) {
    case Path::Verb::MoveTo: return 'M';
    case Path::Verb::LineTo: return 'L';
    case Path::Verb::QuadTo: return 'Q';
    case Path::Verb::CurveTo: return 'C';
    case Path::Verb::ClosePath: return 'Z';
  }
  UTILS_UNREACHABLE();  // LCOV_EXCL_LINE
}

}  // namespace

RcString Path::toSVGPathData() const {
  std::string out;
  out.reserve(commands_.size() * 12);  // Rough estimate: ~12 chars per command.

  for (const auto& cmd : commands_) {
    if (cmd.verb == Verb::MoveTo && cmd.isInternal) {
      continue;  // Not in the path data, and written out it would add a vertex.
    }
    if (!out.empty()) {
      out += ' ';
    }

    out += SVGCommandLetter(cmd.verb);
    if (cmd.verb == Verb::ClosePath) {
      for (uint16_t i = 0; i < cmd.repeatedCloses; ++i) {
        out += " Z";
      }
      continue;
    }
    for (size_t i = 0; i < pointsPerVerb(cmd.verb); ++i) {
      const Vector2d& point = points_[cmd.pointIndex + i];
      out += ' ';
      out += detail::FormatNumberForSVG(point.x);
      out += ' ';
      out += detail::FormatNumberForSVG(point.y);
    }
  }

  return RcString(out);
}

std::ostream& operator<<(std::ostream& os, const Path& path) {
  for (const auto& cmd : path.commands_) {
    os << cmd.verb;
    const size_t n = Path::pointsPerVerb(cmd.verb);
    for (size_t j = 0; j < n; ++j) {
      os << " " << path.points_[cmd.pointIndex + j];
    }
    os << "\n";
  }
  return os;
}

namespace {

/// Appends line segments for a quadratic curve and adds their number to \p segments.
bool flattenQuadratic(PathBuilder& builder, const Vector2d& p0, const Vector2d& p1,
                      const Vector2d& p2, double tolerance, int depth, std::size_t& segments) {
  if (builder.exceededMaximumPoints()) {
    return false;
  }
  const Vector2d mid = (p0 + p2) * 0.5;
  const double dist = (p1 - mid).length();

  if (dist <= tolerance) {
    builder.lineTo(p2);
    ++segments;
    return !builder.exceededMaximumPoints();
  }
  if (depth >= Path::kMaximumFlattenSubdivisionDepth) {
    builder.lineTo(p2);
    ++segments;
    return !builder.exceededMaximumPoints();
  }

  auto [left, right] = SplitQuadratic(p0, p1, p2, 0.5);
  if (!flattenQuadratic(builder, left[0], left[1], left[2], tolerance, depth + 1, segments)) {
    return false;
  }
  return flattenQuadratic(builder, right[0], right[1], right[2], tolerance, depth + 1, segments);
}

/// Appends line segments for a cubic curve and adds their number to \p segments.
bool flattenCubic(PathBuilder& builder, const Vector2d& p0, const Vector2d& p1, const Vector2d& p2,
                  const Vector2d& p3, double tolerance, int depth, std::size_t& segments) {
  if (builder.exceededMaximumPoints()) {
    return false;
  }
  const Vector2d d1 = p1 - (p0 * (2.0 / 3.0) + p3 * (1.0 / 3.0));
  const Vector2d d2 = p2 - (p0 * (1.0 / 3.0) + p3 * (2.0 / 3.0));
  const double dist = std::max(d1.length(), d2.length());

  if (dist <= tolerance) {
    builder.lineTo(p3);
    ++segments;
    return !builder.exceededMaximumPoints();
  }
  if (depth >= Path::kMaximumFlattenSubdivisionDepth) {
    builder.lineTo(p3);
    ++segments;
    return !builder.exceededMaximumPoints();
  }

  auto [left, right] = SplitCubic(p0, p1, p2, p3, 0.5);
  if (!flattenCubic(builder, left[0], left[1], left[2], left[3], tolerance, depth + 1, segments)) {
    return false;
  }
  return flattenCubic(builder, right[0], right[1], right[2], right[3], tolerance, depth + 1,
                      segments);
}

}  // namespace

namespace {

/// One drawing command of a subpath, paired with the point it starts from.
struct ReversibleSegment {
  Path::Verb verb;      ///< The command's verb. Never MoveTo or ClosePath.
  uint32_t pointIndex;  ///< Index of the command's first point in the owning path.
  Vector2d start;       ///< Point the command starts from, which its reverse ends at.
};

/// Returns the point a drawing command ends at.
Vector2d CommandEndPoint(const ReversibleSegment& segment, std::span<const Vector2d> points) {
  switch (segment.verb) {
    case Path::Verb::QuadTo: return points[segment.pointIndex + 1];
    case Path::Verb::CurveTo: return points[segment.pointIndex + 2];
    default: return points[segment.pointIndex];
  }
}

/// Collects the drawing commands of one subpath into \p outSegments and its start point into
/// \p outStart, returning whether the subpath is closed. ClosePath is left out of the segments:
/// its implicit line back to the subpath start is retraced separately, because a reversed closed
/// subpath both begins and ends at that same point.
bool CollectSubpathSegments(std::span<const Path::Command> commands,
                            std::span<const Vector2d> points, size_t begin, size_t end,
                            std::vector<ReversibleSegment>& outSegments, Vector2d& outStart) {
  outStart = points[commands[begin].pointIndex];
  bool closed = false;
  Vector2d current = outStart;
  for (size_t i = begin; i < end; ++i) {
    const auto& cmd = commands[i];
    if (cmd.verb == Path::Verb::MoveTo) {
      outStart = points[cmd.pointIndex];
      current = outStart;
    } else if (cmd.verb == Path::Verb::ClosePath) {
      closed = true;
      current = outStart;
    } else {
      outSegments.push_back({cmd.verb, cmd.pointIndex, current});
      current = CommandEndPoint(outSegments.back(), points);
    }
  }

  return closed;
}

/// Appends a segment traversed backwards, ending at the point it originally started from.
void AppendReversedSegment(PathBuilder& builder, const ReversibleSegment& segment,
                           std::span<const Vector2d> points) {
  switch (segment.verb) {
    case Path::Verb::QuadTo: builder.quadTo(points[segment.pointIndex], segment.start); break;
    case Path::Verb::CurveTo:
      builder.curveTo(points[segment.pointIndex + 1], points[segment.pointIndex], segment.start);
      break;
    default: builder.lineTo(segment.start); break;
  }
}

/// Appends the subpath spanning commands `[begin, end)` to \p builder, traversed backwards.
void AppendReversedSubpath(PathBuilder& builder, std::span<const Path::Command> commands,
                           std::span<const Vector2d> points, size_t begin, size_t end) {
  std::vector<ReversibleSegment> segments;
  Vector2d subpathStart;
  const bool closed = CollectSubpathSegments(commands, points, begin, end, segments, subpathStart);
  const Vector2d lastPoint =
      segments.empty() ? subpathStart : CommandEndPoint(segments.back(), points);

  // Forward travel of a closed subpath ends back where it started.
  builder.moveTo(closed ? subpathStart : lastPoint);
  if (closed && lastPoint != subpathStart) {
    builder.lineTo(lastPoint);
  }

  for (size_t i = segments.size(); i-- > 0;) {
    // In a closed subpath the reverse of the first segment lands back on the subpath start, which
    // the trailing ClosePath already draws when that segment is a straight line.
    const bool drawnByClosePath = closed && i == 0 && segments[i].verb == Path::Verb::LineTo;
    if (!drawnByClosePath) {
      AppendReversedSegment(builder, segments[i], points);
    }
  }

  if (closed) {
    builder.closePath();
  }
}

}  // namespace

Path Path::reversed() const {
  // Subpath command ranges in document order. A subpath starts at each MoveTo.
  std::vector<std::pair<size_t, size_t>> subpaths;
  for (size_t i = 0; i < commands_.size(); ++i) {
    if (subpaths.empty() || commands_[i].verb == Verb::MoveTo) {
      subpaths.emplace_back(i, i + 1);
    } else {
      subpaths.back().second = i + 1;
    }
  }

  PathBuilder builder;
  for (auto subpath = subpaths.rbegin(); subpath != subpaths.rend(); ++subpath) {
    AppendReversedSubpath(builder, commands_, points_, subpath->first, subpath->second);
  }

  return builder.build();
}

Path Path::flatten(double tolerance) const {
  if (!std::isfinite(tolerance) || tolerance <= 0.0) {
    return Path();
  }
  PathBuilder builder;

  if (!flattenInto(builder, tolerance, /*strokeHalfWidth=*/0.0, /*endsInsideCurve=*/nullptr)) {
    return Path();
  }
  return builder.build();
}

namespace {

/// Length of the control polygon through \p polygon.
double controlPolygonLength(std::initializer_list<Vector2d> polygon) {
  double length = 0.0;
  const Vector2d* previous = polygon.begin();
  for (const Vector2d& point : polygon) {
    length += point.distance(*previous);
    previous = &point;
  }
  return length;
}

/// Flattening tolerance for the centerline curve with the control polygon \p polygon in a stroke of
/// \p halfWidth. The stroke edge turns with the curve at a distance of the half width, so the error
/// of a curve smaller than that grows by the ratio of the two sizes at the edge. Without this, a
/// tiny circle flattens to a few segments and its wide stroke becomes a polygon.
double strokeCurveTolerance(std::initializer_list<Vector2d> polygon, double tolerance,
                            double halfWidth) {
  const double length = controlPolygonLength(polygon);
  return length > 0.0 && length < halfWidth ? tolerance * (length / halfWidth) : tolerance;
}

}  // namespace

bool Path::flattenInto(PathBuilder& builder, double tolerance, double strokeHalfWidth,
                       std::vector<bool>* endsInsideCurve) const {
  const auto recordSegments = [endsInsideCurve](std::size_t segments) {
    if (endsInsideCurve != nullptr) {
      endsInsideCurve->insert(endsInsideCurve->end(), segments - 1, true);
      endsInsideCurve->push_back(false);
    }
  };

  for (size_t i = 0; i < commands_.size(); ++i) {
    if (builder.exceededMaximumPoints()) {
      return false;
    }
    const auto& cmd = commands_[i];
    switch (cmd.verb) {
      case Verb::MoveTo: builder.moveTo(points_[cmd.pointIndex]); break;

      case Verb::LineTo:
        builder.lineTo(points_[cmd.pointIndex]);
        recordSegments(1);
        break;

      case Verb::QuadTo: {
        const Vector2d start = findStartPoint(commands_, points_, i);
        const Vector2d& control = points_[cmd.pointIndex];
        const Vector2d& end = points_[cmd.pointIndex + 1];
        const double curveTolerance =
            strokeCurveTolerance({start, control, end}, tolerance, strokeHalfWidth);
        std::size_t segments = 0;
        if (!flattenQuadratic(builder, start, control, end, curveTolerance, 0, segments)) {
          return false;
        }
        recordSegments(segments);
        break;
      }

      case Verb::CurveTo: {
        const Vector2d start = findStartPoint(commands_, points_, i);
        const Vector2d& c1 = points_[cmd.pointIndex];
        const Vector2d& c2 = points_[cmd.pointIndex + 1];
        const Vector2d& end = points_[cmd.pointIndex + 2];
        const double curveTolerance =
            strokeCurveTolerance({start, c1, c2, end}, tolerance, strokeHalfWidth);
        std::size_t segments = 0;
        if (!flattenCubic(builder, start, c1, c2, end, curveTolerance, 0, segments)) {
          return false;
        }
        recordSegments(segments);
        break;
      }

      case Verb::ClosePath: builder.closePath(); break;
    }
  }
  return !builder.exceededMaximumPoints();
}

namespace {

/// Compute the perpendicular normal (left-hand side) of a line segment from \p a to \p b.
/// Returns a unit vector pointing to the left of the segment direction.
Vector2d segmentNormal(const Vector2d& a, const Vector2d& b) {
  const Vector2d d = b - a;
  // Rotate 90 degrees counter-clockwise: (dx, dy) -> (-dy, dx)
  return Vector2d(-d.y, d.x).normalize();
}

/// Result of computing the miter (intersection) point of two offset lines.
struct MiterResult {
  bool valid = false;       ///< True if a finite miter point exists.
  Vector2d point;           ///< The miter point (intersection of the two offset lines).
  double lengthFromVertex;  ///< Distance from the original vertex to the miter point.
};

/// Compute the intersection point of the two offset lines.
///
/// `prevNormal` and `curNormal` are the (unit) outward normals of the two adjacent
/// segments *on the current contour side* - for the inside-of-turn branch the
/// caller passes the true normals; for the outside branch the caller also passes
/// the true outward normals of the contour it's currently tracing. Both offset
/// lines are `{ x : x·n = vertex·n + halfWidth }`, and their intersection lies
/// at `vertex + miterUnit * (halfWidth / cosHalfAngle)` where
/// `cosHalfAngle = |prevNormal + curNormal| / 2`. This is the same formula used
/// by `ComputeMiter` in `strokeMiterBounds` - expressed as
/// `halfWidth / cos(halfAngleBetweenNormals)`, which equals
/// `halfWidth / sin(interiorHalfAngleAtVertex)` (the textbook SVG miter
/// formula). Importantly, this is NOT `halfWidth / sinHalfAngle`: that earlier
/// formulation happened to be correct for 90° corners (where sin=cos at 45°)
/// but drifts for any other turn - undershooting sharp inside corners of open
/// paths (the inverted-V symptom) and overshooting gentle outside
/// corners.
MiterResult computeMiterPoint(const Vector2d& vertex, const Vector2d& prevNormal,
                              const Vector2d& curNormal, double halfWidth) {
  MiterResult result;
  const Vector2d miterDir = prevNormal + curNormal;
  const double miterDirLen = miterDir.length();
  if (NearZero(miterDirLen, 1e-10)) {
    // 180° turn: offset lines are parallel; no finite miter.
    return result;
  }

  const Vector2d miterUnit = miterDir * (1.0 / miterDirLen);
  // cosHalfAngle = cos(half the angle between the two normals) = |n1+n2|/2.
  // Equivalently, it is sin(half the interior angle at the vertex): rotating
  // both normals 90° yields segment-direction unit vectors, which preserves
  // all relative angles.
  const double cosHalfAngle = miterDirLen * 0.5;
  if (NearZero(cosHalfAngle, 1e-10)) {
    return result;
  }

  result.valid = true;
  result.lengthFromVertex = halfWidth / cosHalfAngle;
  result.point = vertex + miterUnit * result.lengthFromVertex;
  return result;
}

/// Represents a subpath extracted from a flattened path (lines only).
struct FlatSubpath {
  std::vector<Vector2d> points;
  /// For each point, whether it joins two segments of the same curve.
  std::vector<bool> insideCurve;
  bool closed = false;
  Vector2d zeroLengthTangent;  ///< Orientation for a synthetic zero-length dash.

  /// Exact tangent normal override at a curve-command boundary vertex.
  ///
  /// When `strokeToFill` flattens curves to polylines, the segment normals at
  /// curve-command endpoints approximate the true tangent direction.  For
  /// borderline miter/bevel decisions the approximation error can push the
  /// miter ratio across the limit, producing a bevel where the exact tangent
  /// would give a miter (the "Geode bevel-fallback corner drift" bug).
  ///
  /// Each override replaces the two segment normals adjacent to the annotated
  /// vertex with the exact tangent normals derived from the original curve
  /// control points.
  struct TangentOverride {
    size_t vertexIndex;       ///< Index into \c points.
    Vector2d incomingNormal;  ///< Exact normal for the segment ending at this vertex.
    Vector2d outgoingNormal;  ///< Exact normal for the segment starting at this vertex.
  };
  std::vector<TangentOverride> tangentOverrides;

  void addPoint(const Vector2d& point, bool isInsideCurve) {
    points.push_back(point);
    insideCurve.push_back(isInsideCurve);
  }

  /// Merge a point at the same position into the last point, which is only inside a curve if both
  /// are.
  void mergeIntoLastPoint(bool isInsideCurve) {
    if (!isInsideCurve && !insideCurve.empty()) {
      insideCurve.back() = false;
    }
  }
};

/// A shared construction point on an edge of the unsplit convex piece.
struct StrokePieceSeam {
  size_t edge;
  Vector2d point;
};

/// Validate the original corners and the separately supplied construction seams.
bool StrokePieceCoordinatesFinite(std::span<const Vector2d> points,
                                  std::span<const StrokePieceSeam> seams) {
  for (const Vector2d& point : points) {
    if (!std::isfinite(point.x) || !std::isfinite(point.y)) {
      return false;
    }
  }
  for (const StrokePieceSeam& seam : seams) {
    UTILS_RELEASE_ASSERT(seam.edge < points.size());
    if (!std::isfinite(seam.point.x) || !std::isfinite(seam.point.y)) {
      return false;
    }
  }
  return true;
}

/// Classify the original corners before subdivision introduces rounded collinear triples.
double StrokePieceOrientation(std::span<const Vector2d> points) {
  double orientation = 0.0;
  for (size_t i = 0; i < points.size(); ++i) {
    const Vector2d& a = points[i];
    const Vector2d& b = points[(i + 1) % points.size()];
    const Vector2d& c = points[(i + 2) % points.size()];
    orientation = (b.x - a.x) * (c.y - b.y) - (b.y - a.y) * (c.x - b.x);
    if (orientation != 0.0) {
      break;
    }
  }
  return orientation;
}

/// Emit the shared points belonging to one edge in the selected winding direction.
void EmitStrokePieceSeams(std::span<const StrokePieceSeam> seams, size_t pointCount, bool reversed,
                          size_t edge, PathBuilder& builder) {
  for (const StrokePieceSeam& seam : seams) {
    const size_t mappedEdge = reversed ? pointCount - 1 - (seam.edge + 1) % pointCount : seam.edge;
    if (mappedEdge == edge && !builder.exceededMaximumPoints()) {
      builder.lineTo(seam.point);
    }
  }
}

/// Emit a convex stroke piece with counter-clockwise winding.
///
/// strokeToFill represents a stroke as a union of overlapping pieces. Keeping
/// every piece positive makes that union stable under FillRule::NonZero.
void EmitPositiveStrokePiece(std::vector<Vector2d> points, PathBuilder& builder,
                             std::span<const StrokePieceSeam> seams = {}) {
  if (builder.exceededMaximumPoints() || points.size() < 3) {
    return;
  }
  // A piece whose corners are not finite, or whose corner products overflow so
  // its orientation is not finite, cannot be wound or rendered. Dropping it
  // would leave a partial stroke, so the whole outline fails closed instead.
  if (!StrokePieceCoordinatesFinite(points, seams)) {
    builder.rejectRemainingCommands();
    return;
  }
  const double orientation = StrokePieceOrientation(points);
  if (!std::isfinite(orientation)) {
    builder.rejectRemainingCommands();
    return;
  }
  if (orientation == 0.0) {
    return;
  }
  const bool reversed = orientation < 0.0;
  if (reversed) {
    std::reverse(points.begin(), points.end());
  }

  builder.moveTo(points.front());
  for (size_t i = 1; i < points.size() && !builder.exceededMaximumPoints(); ++i) {
    EmitStrokePieceSeams(seams, points.size(), reversed, i - 1, builder);
    builder.lineTo(points[i]);
  }
  EmitStrokePieceSeams(seams, points.size(), reversed, points.size() - 1, builder);
  builder.closePath();
}

void EmitRoundCapPiece(const Vector2d& point, const Vector2d& outwardDirection, double halfWidth,
                       double flattenTolerance, PathBuilder& builder) {
  const Vector2d normal(-outwardDirection.y, outwardDirection.x);
  const int numSteps = BoundedRoundStrokeSubdivisionSteps(
      point, halfWidth, MathConstants<double>::kPi, halfWidth * 2.0, flattenTolerance, 8);
  std::vector<Vector2d> points;
  points.reserve(static_cast<size_t>(numSteps) + 2);
  points.push_back(point);
  const double startAngle = std::atan2(normal.y, normal.x);
  for (int step = 0; step <= numSteps; ++step) {
    const double t = static_cast<double>(step) / static_cast<double>(numSteps);
    const double angle = startAngle - MathConstants<double>::kPi * t;
    if (step == 0) {
      points.push_back(point + normal * halfWidth);
    } else if (step == numSteps) {
      points.push_back(point - normal * halfWidth);
    } else {
      points.push_back(point + Vector2d(std::cos(angle), std::sin(angle)) * halfWidth);
    }
  }
  EmitPositiveStrokePiece(std::move(points), builder);
}

void EmitCapPiece(const Vector2d& point, const Vector2d& outwardDirection, double halfWidth,
                  LineCap cap, double flattenTolerance, PathBuilder& builder) {
  if (cap == LineCap::Butt) {
    return;
  }
  if (cap == LineCap::Round) {
    EmitRoundCapPiece(point, outwardDirection, halfWidth, flattenTolerance, builder);
    return;
  }

  const Vector2d normal(-outwardDirection.y, outwardDirection.x);
  const std::array<StrokePieceSeam, 1> seams{{{3, point}}};
  EmitPositiveStrokePiece(
      {point + normal * halfWidth, point + normal * halfWidth + outwardDirection * halfWidth,
       point - normal * halfWidth + outwardDirection * halfWidth, point - normal * halfWidth},
      builder, seams);
}

/// Emit the sector of a round join that sweeps \p sweep radians in \p numSteps chords.
void EmitRoundJoinSector(const Vector2d& vertex, const Vector2d& previousOuterNormal,
                         const Vector2d& currentOuterNormal, double halfWidth, double sweep,
                         int numSteps, PathBuilder& builder) {
  std::vector<Vector2d> points;
  points.reserve(static_cast<size_t>(numSteps) + 2);
  points.push_back(vertex);
  points.push_back(vertex + previousOuterNormal * halfWidth);
  for (int step = 1; step < numSteps; ++step) {
    const double angle = sweep * (static_cast<double>(step) / static_cast<double>(numSteps));
    points.push_back(vertex + previousOuterNormal.rotate(angle) * halfWidth);
  }
  points.push_back(vertex + currentOuterNormal * halfWidth);
  EmitPositiveStrokePiece(std::move(points), builder);
}

/// Emit the rounded exterior sector between two outer normals.
void EmitRoundJoinPiece(const Vector2d& vertex, const Vector2d& previousOuterNormal,
                        const Vector2d& currentOuterNormal, double halfWidth, double turn,
                        double flattenTolerance, PathBuilder& builder) {
  const double alignment = previousOuterNormal.dot(currentOuterNormal);
  const double sweep = std::atan2(turn, alignment);
  // Near-reversal sectors use the same subdivision density as round caps.
  const int numSteps =
      NearZero(turn, 1e-10) && alignment < 0.0
          ? BoundedRoundStrokeSubdivisionSteps(vertex, halfWidth, sweep, halfWidth * 2.0,
                                               flattenTolerance, 8)
          : BoundedRoundStrokeSubdivisionSteps(vertex, halfWidth, sweep,
                                               Abs(sweep) * halfWidth / 2.0, flattenTolerance, 4);
  EmitRoundJoinSector(vertex, previousOuterNormal, currentOuterNormal, halfWidth, sweep, numSteps,
                      builder);
}

/// Emits the full miter, or a bevel when it exceeds the miter limit.
void EmitMiterJoinPiece(const Vector2d& vertex, const Vector2d& previousOuterNormal,
                        const Vector2d& currentOuterNormal, double halfWidth,
                        const StrokeStyle& style, PathBuilder& builder) {
  const MiterResult miter =
      computeMiterPoint(vertex, previousOuterNormal, currentOuterNormal, halfWidth);
  const Vector2d previousOuter = vertex + previousOuterNormal * halfWidth;
  const Vector2d currentOuter = vertex + currentOuterNormal * halfWidth;
  if (miter.valid && miter.lengthFromVertex / halfWidth <= style.miterLimit) {
    EmitPositiveStrokePiece({vertex, previousOuter, miter.point, currentOuter}, builder);
  } else {
    EmitPositiveStrokePiece({vertex, previousOuter, currentOuter}, builder);
  }
}

void EmitOutsideJoinPiece(const Vector2d& vertex, const Vector2d& previousNormal,
                          const Vector2d& currentNormal, double halfWidth, const StrokeStyle& style,
                          double flattenTolerance, PathBuilder& builder) {
  const double turn = previousNormal.x * currentNormal.y - previousNormal.y * currentNormal.x;
  if (turn == 0.0) {
    if (previousNormal.dot(currentNormal) < 0.0 && style.join == LineJoin::Round) {
      EmitRoundCapPiece(vertex, Vector2d(previousNormal.y, -previousNormal.x), halfWidth,
                        flattenTolerance, builder);
    }
    return;
  }

  const double outsideSign = turn > 0.0 ? -1.0 : 1.0;
  const Vector2d previousOuterNormal = previousNormal * outsideSign;
  const Vector2d currentOuterNormal = currentNormal * outsideSign;
  const Vector2d previousOuter = vertex + previousOuterNormal * halfWidth;
  const Vector2d currentOuter = vertex + currentOuterNormal * halfWidth;

  if (style.join == LineJoin::Bevel) {
    EmitPositiveStrokePiece({vertex, previousOuter, currentOuter}, builder);
    return;
  }

  if (style.join == LineJoin::Miter) {
    EmitMiterJoinPiece(vertex, previousOuterNormal, currentOuterNormal, halfWidth, style, builder);
    return;
  }

  EmitRoundJoinPiece(vertex, previousOuterNormal, currentOuterNormal, halfWidth, turn,
                     flattenTolerance, builder);
}

/// Whether \p join stays within \p flattenTolerance of the round edge that the stroke of a curve
/// has between the unit normals \p previousNormal and \p currentNormal.
bool JoinFollowsRoundEdge(const Vector2d& previousNormal, const Vector2d& currentNormal,
                          double halfWidth, LineJoin join, double flattenTolerance) {
  if (join == LineJoin::Round) {
    return true;
  }
  const double cosHalfAngle = (previousNormal + currentNormal).length() * 0.5;
  // A bevel cuts off the height of the sector, and the tip of a miter sticks out by a little more.
  return join == LineJoin::Bevel
             ? halfWidth * (1.0 - cosHalfAngle) <= flattenTolerance
             : halfWidth * (1.0 - cosHalfAngle) <= flattenTolerance * cosHalfAngle;
}

/// Emit the outside piece between two segments of the same curve. A curve has no corner there, so
/// the piece is round, with as few chords as the tolerance allows.
void EmitCurveJoinPiece(const Vector2d& vertex, const Vector2d& previousNormal,
                        const Vector2d& currentNormal, double halfWidth, double flattenTolerance,
                        PathBuilder& builder) {
  const double turn = previousNormal.x * currentNormal.y - previousNormal.y * currentNormal.x;
  const double alignment = previousNormal.dot(currentNormal);
  if (turn == 0.0) {
    if (alignment < 0.0) {
      EmitRoundCapPiece(vertex, Vector2d(previousNormal.y, -previousNormal.x), halfWidth,
                        flattenTolerance, builder);
    }
    return;
  }
  const double outsideSign = turn > 0.0 ? -1.0 : 1.0;
  const double sweep = std::atan2(turn, alignment);
  EmitRoundJoinSector(vertex, previousNormal * outsideSign, currentNormal * outsideSign, halfWidth,
                      sweep,
                      BoundedRoundStrokeSubdivisionSteps(vertex, halfWidth, sweep,
                                                         /*widthSteps=*/0.0, flattenTolerance,
                                                         /*minimumSteps=*/1),
                      builder);
}

/// Extracts the subpaths of a flattened path without exceeding a number of points.
class SubpathExtractor {
public:
  explicit SubpathExtractor(std::size_t maximumPoints) : maximumPoints_(maximumPoints) {}

  bool moveTo(const Vector2d& point) {
    finishOpenSubpath();
    moveToPoint_ = point;
    return addPoint(point, /*isInsideCurve=*/false);
  }

  bool lineTo(const Vector2d& point, bool isInsideCurve) { return addPoint(point, isInsideCurve); }

  bool closePath() {
    // Add the closing line back to the moveTo if needed (including zero-length `M x y Z`
    // subpaths, which need two points to emit round/square caps).
    if (!current_.points.empty() &&
        (current_.points.size() == 1 ||
         current_.points.back().distanceSquared(moveToPoint_) > 1e-20) &&
        !addPoint(moveToPoint_, /*isInsideCurve=*/false)) {
      return false;
    }
    current_.closed = true;
    subpaths_.push_back(std::move(current_));
    current_ = FlatSubpath();
    return addPoint(moveToPoint_, /*isInsideCurve=*/false);
  }

  std::vector<FlatSubpath> finish() {
    finishOpenSubpath();
    return std::move(subpaths_);
  }

private:
  bool addPoint(const Vector2d& point, bool isInsideCurve) {
    if (extractedPoints_ >= maximumPoints_) {
      return false;
    }
    current_.addPoint(point, isInsideCurve);
    ++extractedPoints_;
    return true;
  }

  void finishOpenSubpath() {
    if (current_.points.size() >= 2) {
      subpaths_.push_back(std::move(current_));
    }
    current_ = FlatSubpath();
  }

  std::size_t maximumPoints_;
  std::size_t extractedPoints_ = 0;
  std::vector<FlatSubpath> subpaths_;
  FlatSubpath current_;
  Vector2d moveToPoint_;
};

/// Extract subpaths from a flattened path without exceeding @p maximumPoints. @p endsInsideCurve
/// has an entry for each LineTo of @p path.
std::optional<std::vector<FlatSubpath>> extractSubpaths(const Path& path,
                                                        const std::vector<bool>& endsInsideCurve,
                                                        std::size_t maximumPoints) {
  SubpathExtractor extractor(maximumPoints);
  std::size_t lineIndex = 0;
  for (const auto& cmd : path.commands()) {
    bool withinLimit = true;
    if (cmd.verb == Path::Verb::MoveTo) {
      withinLimit = extractor.moveTo(path.points()[cmd.pointIndex]);
    } else if (cmd.verb == Path::Verb::LineTo) {
      withinLimit = extractor.lineTo(path.points()[cmd.pointIndex], endsInsideCurve[lineIndex++]);
    } else if (cmd.verb == Path::Verb::ClosePath) {
      withinLimit = extractor.closePath();
    }
    if (!withinLimit) {
      return std::nullopt;
    }
  }
  return extractor.finish();
}

/// Compute the exit tangent direction at the end of a path command.
///
/// For curves, this is derived from the last control-point → endpoint vector,
/// with fallback to earlier control points if degenerate.  Returns a non-zero
/// vector, or (0,0) if all fallbacks are degenerate.
Vector2d commandExitTangent(Path::Verb verb, const Vector2d& start, std::span<const Vector2d> pts,
                            size_t pointIndex) {
  constexpr double kDegenerateSquared = 1e-20;
  switch (verb) {
    case Path::Verb::CurveTo: {
      Vector2d t = pts[pointIndex + 2] - pts[pointIndex + 1];  // end - c2
      if (t.lengthSquared() > kDegenerateSquared) {
        return t;
      }
      t = pts[pointIndex + 2] - pts[pointIndex];  // end - c1
      if (t.lengthSquared() > kDegenerateSquared) {
        return t;
      }
      return pts[pointIndex + 2] - start;  // end - start
    }
    case Path::Verb::QuadTo: {
      Vector2d t = pts[pointIndex + 1] - pts[pointIndex];  // end - control
      if (t.lengthSquared() > kDegenerateSquared) {
        return t;
      }
      return pts[pointIndex + 1] - start;  // end - start
    }
    case Path::Verb::LineTo: return pts[pointIndex] - start;
    default: return Vector2d(0, 0);
  }
}

/// Compute the entry tangent direction at the start of a path command.
///
/// For curves, this is derived from the startpoint → first-control-point vector,
/// with fallback to later control points if degenerate.
Vector2d commandEntryTangent(Path::Verb verb, const Vector2d& start, std::span<const Vector2d> pts,
                             size_t pointIndex) {
  constexpr double kDegenerateSquared = 1e-20;
  switch (verb) {
    case Path::Verb::CurveTo: {
      Vector2d t = pts[pointIndex] - start;  // c1 - start
      if (t.lengthSquared() > kDegenerateSquared) {
        return t;
      }
      t = pts[pointIndex + 1] - start;  // c2 - start
      if (t.lengthSquared() > kDegenerateSquared) {
        return t;
      }
      return pts[pointIndex + 2] - start;  // end - start
    }
    case Path::Verb::QuadTo: {
      Vector2d t = pts[pointIndex] - start;  // control - start
      if (t.lengthSquared() > kDegenerateSquared) {
        return t;
      }
      return pts[pointIndex + 1] - start;  // end - start
    }
    case Path::Verb::LineTo: return pts[pointIndex] - start;
    default: return Vector2d(0, 0);
  }
}

/// Walks the commands of a path and stores the exact tangent normals of each junction next to a
/// curve in the matching \ref FlatSubpath.
///
/// When `Path::flatten` converts curves to polylines, the resulting segment directions at curve
/// endpoints approximate but don't exactly match the true tangent. The error can flip a miter or
/// bevel decision, or give a smooth junction a miter that sticks out of the stroke, so
/// `strokeSubpath` uses the stored normals instead of the segment normals.
class CurveBoundaryOverrides {
public:
  CurveBoundaryOverrides(std::span<const Vector2d> points, std::vector<FlatSubpath>& subpaths)
      : points_(points), subpaths_(subpaths) {}

  /// Visit the next command of the original, unflattened path.
  void visit(const Path::Command& command) {
    switch (command.verb) {
      case Path::Verb::MoveTo:
        if (hasCommands_) {
          finishSubpath();
        }
        moveToIndex_ = command.pointIndex;
        currentPoint_ = points_[moveToIndex_];
        break;
      case Path::Verb::ClosePath: closeSubpath(); break;
      default: addCommand({command.verb, currentPoint_, command.pointIndex}); break;
    }
  }

private:
  /// One drawing command, with the point that it starts from.
  struct DrawnCommand {
    Path::Verb verb;
    Vector2d start;
    size_t pointIndex;

    bool isCurve() const { return verb != Path::Verb::LineTo; }
  };

  /// Exact normals on both sides of a junction.
  struct JunctionNormals {
    Vector2d incoming;
    Vector2d outgoing;
  };

  Vector2d endPoint(const DrawnCommand& command) const {
    switch (command.verb) {
      case Path::Verb::CurveTo: return points_[command.pointIndex + 2];
      case Path::Verb::QuadTo: return points_[command.pointIndex + 1];
      default: return points_[command.pointIndex];
    }
  }

  /// Whether \p command leaves its start point.
  bool hasLength(const DrawnCommand& command) const {
    return commandEntryTangent(command.verb, command.start, points_, command.pointIndex)
               .lengthSquared() > 1e-20;
  }

  /// Returns the exact normals where \p from meets \p to, or nullopt between two lines and for
  /// commands without a direction.
  std::optional<JunctionNormals> junctionNormals(const DrawnCommand& from,
                                                 const DrawnCommand& to) const {
    if (!from.isCurve() && !to.isCurve()) {
      return std::nullopt;
    }
    constexpr double kDegenerateSquared = 1e-20;
    const Vector2d exit = commandExitTangent(from.verb, from.start, points_, from.pointIndex);
    const Vector2d entry = commandEntryTangent(to.verb, to.start, points_, to.pointIndex);
    if (!(exit.lengthSquared() > kDegenerateSquared) ||
        !(entry.lengthSquared() > kDegenerateSquared)) {
      return std::nullopt;
    }
    return JunctionNormals{Vector2d(-exit.y, exit.x).normalize(),
                           Vector2d(-entry.y, entry.x).normalize()};
  }

  void addCommand(const DrawnCommand& command) {
    hasCommands_ = true;
    currentPoint_ = endPoint(command);
    // A command without a length has no direction, so the commands around it meet each other.
    if (!hasLength(command)) {
      return;
    }
    if (!previous_.has_value()) {
      first_ = command;
    } else if (const auto normals = junctionNormals(*previous_, command)) {
      attachInterior(command.start, *normals);
    }
    previous_ = command;
  }

  /// Attach normals to the next vertex of the current subpath at \p vertex. The search only moves
  /// forward, so a path that revisits a point does not match an earlier junction.
  void attachInterior(const Vector2d& vertex, const JunctionNormals& normals) {
    if (subpathIndex_ >= subpaths_.size()) {
      return;
    }
    FlatSubpath& flat = subpaths_[subpathIndex_];
    for (size_t j = cursorVertex_; j + 1 < flat.points.size(); ++j) {
      if (flat.points[j] == vertex) {
        flat.tangentOverrides.push_back({j, normals.incoming, normals.outgoing});
        cursorVertex_ = j + 1;
        return;
      }
    }
  }

  void closeSubpath() {
    // A path that ends elsewhere gets a closing line, so its last command does not meet the first
    // one. This is the distance check that adds that line to the flattened subpath.
    if (previous_.has_value() && currentPoint_.distanceSquared(points_[moveToIndex_]) <= 1e-20) {
      if (const auto normals = junctionNormals(*previous_, *first_)) {
        attachClosing(*normals);
      }
    }
    finishSubpath();
  }

  /// Attach normals to the junction that joins the last segment to the first one. The flattened
  /// subpath stores this point as both its first and its last vertex.
  void attachClosing(const JunctionNormals& normals) {
    if (subpathIndex_ >= subpaths_.size() || subpaths_[subpathIndex_].points.size() < 2) {
      return;
    }
    FlatSubpath& flat = subpaths_[subpathIndex_];
    // Later overrides win when a curve flattens to one segment. Keep them in vertex order so that
    // each such segment takes the normal at its end.
    flat.tangentOverrides.insert(flat.tangentOverrides.begin(),
                                 {0, normals.incoming, normals.outgoing});
    flat.tangentOverrides.push_back({flat.points.size() - 1, normals.incoming, normals.outgoing});
  }

  void finishSubpath() {
    ++subpathIndex_;
    cursorVertex_ = 1;
    hasCommands_ = false;
    first_.reset();
    previous_.reset();
  }

  std::span<const Vector2d> points_;
  std::vector<FlatSubpath>& subpaths_;
  size_t subpathIndex_ = 0;  ///< Counts subpaths the way they are extracted from the flat path.
  size_t cursorVertex_ = 1;
  size_t moveToIndex_ = 0;
  Vector2d currentPoint_;
  bool hasCommands_ = false;              ///< Whether the current subpath has a drawing command.
  std::optional<DrawnCommand> first_;     ///< First command with a length in the current subpath.
  std::optional<DrawnCommand> previous_;  ///< Last command with a length in the current subpath.
};

/// Populate the tangent overrides of \p subpaths, which were extracted from the flattened
/// \p originalPath.
void computeCurveBoundaryOverrides(const Path& originalPath, std::vector<FlatSubpath>& subpaths) {
  CurveBoundaryOverrides overrides(originalPath.points(), subpaths);
  for (const Path::Command& command : originalPath.commands()) {
    overrides.visit(command);
  }
}

/// Test whether all points coincide under the existing subpath distance check.
bool AllStrokePointsCoincident(std::span<const Vector2d> pts) {
  const size_t n = pts.size();
  for (size_t i = 1; i < n; ++i) {
    if (pts[i].distanceSquared(pts[0]) > 1e-20) {
      return false;
    }
  }
  return true;
}

/// A coincident subpath emits only its cap-shaped region.
void EmitZeroLengthStroke(const FlatSubpath& subpath, double halfWidth, const StrokeStyle& style,
                          double flattenTolerance, PathBuilder& builder) {
  const auto& pts = subpath.points;
  if (style.cap == LineCap::Butt) {
    return;
  }
  const Vector2d p = pts[0];
  if (style.cap == LineCap::Square) {
    Vector2d tangent = subpath.zeroLengthTangent.normalize();
    if (tangent.lengthSquared() <= 1e-20) {
      tangent = Vector2d(1.0, 0.0);
    }
    const Vector2d normal(-tangent.y, tangent.x);
    EmitPositiveStrokePiece(
        {p - tangent * halfWidth - normal * halfWidth, p + tangent * halfWidth - normal * halfWidth,
         p + tangent * halfWidth + normal * halfWidth,
         p - tangent * halfWidth + normal * halfWidth},
        builder);
    return;
  }
  // Approximate the round point cap with the existing bounded circle subdivision.
  const int numSteps = BoundedRoundStrokeSubdivisionSteps(
      p, halfWidth, 2.0 * MathConstants<double>::kPi, halfWidth * 4.0, flattenTolerance, 16);
  std::vector<Vector2d> points;
  points.reserve(static_cast<size_t>(numSteps));
  for (int s = 0; s < numSteps; ++s) {
    const double angle =
        (static_cast<double>(s) / static_cast<double>(numSteps)) * 2.0 * MathConstants<double>::kPi;
    points.push_back(
        Vector2d(p.x + std::cos(angle) * halfWidth, p.y + std::sin(angle) * halfWidth));
  }
  EmitPositiveStrokePiece(std::move(points), builder);
}

/// Apply command-boundary normals after computing all segment chords and lengths. Each normal
/// reaches the closest segment that has a length, and covers the segments without one before it.
void ApplyStrokeTangentOverrides(const FlatSubpath& subpath, std::span<Vector2d> normals) {
  const size_t numSegments = normals.size();
  const auto hasLength = [&subpath](size_t segment) {
    return subpath.points[segment].distanceSquared(subpath.points[segment + 1]) > 1e-20;
  };
  for (const auto& override : subpath.tangentOverrides) {
    for (size_t i = std::min(override.vertexIndex, numSegments); i > 0; --i) {
      normals[i - 1] = override.incomingNormal;
      if (hasLength(i - 1)) {
        break;
      }
    }
    for (size_t i = override.vertexIndex; i < numSegments; ++i) {
      normals[i] = override.outgoingNormal;
      if (hasLength(i)) {
        break;
      }
    }
  }
}

/// Emit segment strips in source order, retaining the indexes used by joins and caps.
bool EmitStrokeSegmentPieces(const FlatSubpath& subpath, std::span<const Vector2d> normals,
                             std::span<const double> segmentLengths, double halfWidth,
                             std::vector<size_t>& activeSegments, PathBuilder& builder) {
  const auto& pts = subpath.points;
  const size_t numSegments = normals.size();
  for (size_t i = 0; i < numSegments; ++i) {
    if (segmentLengths[i] > 0.0 && normals[i].lengthSquared() > 0.0) {
      activeSegments.push_back(i);
      const Vector2d offset = normals[i] * halfWidth;
      const std::array<StrokePieceSeam, 2> seams{{{0, pts[i]}, {2, pts[i + 1]}}};
      EmitPositiveStrokePiece(
          {pts[i] + offset, pts[i] - offset, pts[i + 1] - offset, pts[i + 1] + offset}, builder,
          seams);
      if (builder.exceededMaximumPoints()) {
        return false;
      }
    }
  }
  return true;
}

/// Emit the joins between active strips, stopping on the same aggregate point limit.
bool EmitStrokeJoinPieces(const FlatSubpath& subpath, std::span<const Vector2d> normals,
                          std::span<const size_t> activeSegments, double halfWidth,
                          const StrokeStyle& style, double flattenTolerance, PathBuilder& builder) {
  const auto& pts = subpath.points;
  // Whether the vertices between two segments, which coincide, are all inside the same curve.
  const auto isInsideCurve = [&subpath](size_t previousSegment, size_t currentSegment) {
    if (currentSegment <= previousSegment) {
      return false;
    }
    for (size_t vertex = previousSegment + 1; vertex <= currentSegment; ++vertex) {
      if (!subpath.insideCurve[vertex]) {
        return false;
      }
    }
    return true;
  };
  const size_t joinCount = subpath.closed ? activeSegments.size() : activeSegments.size() - 1;
  for (size_t i = 0; i < joinCount; ++i) {
    const size_t previousSegment = activeSegments[i];
    const size_t currentSegment = activeSegments[(i + 1) % activeSegments.size()];
    if (isInsideCurve(previousSegment, currentSegment) &&
        !JoinFollowsRoundEdge(normals[previousSegment], normals[currentSegment], halfWidth,
                              style.join, flattenTolerance)) {
      EmitCurveJoinPiece(pts[currentSegment], normals[previousSegment], normals[currentSegment],
                         halfWidth, flattenTolerance, builder);
    } else {
      EmitOutsideJoinPiece(pts[currentSegment], normals[previousSegment], normals[currentSegment],
                           halfWidth, style, flattenTolerance, builder);
    }
    if (builder.exceededMaximumPoints()) {
      return false;
    }
  }
  return true;
}

/// Build the stroke outline for a single subpath, subdividing round pieces to
/// @p flattenTolerance.
void strokeSubpath(const FlatSubpath& subpath, const StrokeStyle& style, double flattenTolerance,
                   PathBuilder& builder) {
  if (builder.exceededMaximumPoints()) {
    return;
  }
  const auto& pts = subpath.points;
  const size_t n = pts.size();
  // One point is a subpath only when it is closed, as in `M x y Z`. A lone moveto has no stroke.
  if (n < 1 || (n < 2 && !subpath.closed)) {
    return;
  }

  const double halfWidth = style.width * 0.5;

  if (AllStrokePointsCoincident(pts)) {
    EmitZeroLengthStroke(subpath, halfWidth, style, flattenTolerance, builder);
    return;
  }

  // A stroke is the union of segment strips, exterior joins, and endpoint
  // caps. Every piece is independently wound counter-clockwise so overlap is
  // stable under the NonZero fill rule, including when a wide stroke engulfs
  // an entire closed contour.
  const size_t numSegments = n - 1;
  std::vector<Vector2d> normals(numSegments);
  std::vector<double> segmentLengths(numSegments);
  std::vector<size_t> activeSegments;
  activeSegments.reserve(numSegments);
  for (size_t i = 0; i < numSegments; ++i) {
    normals[i] = segmentNormal(pts[i], pts[i + 1]);
    segmentLengths[i] = (pts[i + 1] - pts[i]).length();
  }

  ApplyStrokeTangentOverrides(subpath, normals);
  if (!EmitStrokeSegmentPieces(subpath, normals, segmentLengths, halfWidth, activeSegments,
                               builder)) {
    return;
  }
  if (activeSegments.empty()) {
    return;
  }
  if (!EmitStrokeJoinPieces(subpath, normals, activeSegments, halfWidth, style, flattenTolerance,
                            builder)) {
    return;
  }

  if (!subpath.closed) {
    const size_t firstSegment = activeSegments.front();
    const size_t lastSegment = activeSegments.back();
    const Vector2d firstOutward(-normals[firstSegment].y, normals[firstSegment].x);
    const Vector2d lastOutward(normals[lastSegment].y, -normals[lastSegment].x);
    EmitCapPiece(pts[firstSegment], firstOutward, halfWidth, style.cap, flattenTolerance, builder);
    EmitCapPiece(pts[lastSegment + 1], lastOutward, halfWidth, style.cap, flattenTolerance,
                 builder);
  }
}

/// Dash pattern of a stroke in user units, with its starting position.
struct ResolvedDashPattern {
  std::vector<double> lengths;  ///< Even-length sequence: on, off, on, off, ...
  double totalLength = 0.0;     ///< Sum of all entries.
  double startPhase = 0.0;      ///< Phase within [0, totalLength) to begin the walk.
  bool pointHasDash = false;    ///< Whether a subpath without a length has a dash on its point.
};

/// Whether the entry of \p pattern at its start phase is a dash, by the rule of SVG 2 section
/// 13.5.7: the first entry that ends at the phase or after it. The end of a dash therefore belongs
/// to the dash, and the end of a gap to the gap, whatever entry follows.
bool PointHasDash(const ResolvedDashPattern& pattern) {
  const double epsilon = pattern.totalLength * 1e-12;
  // Rounding can leave the phase of a whole pattern just below its length.
  const double phase =
      pattern.totalLength - pattern.startPhase <= epsilon ? 0.0 : pattern.startPhase;
  double entryEnd = 0.0;
  for (size_t i = 0; i < pattern.lengths.size(); ++i) {
    entryEnd += pattern.lengths[i];
    if (entryEnd + epsilon >= phase) {
      return i % 2u == 0u;
    }
  }
  return false;
}

/// Whether \p rawDashes describes dashes. Any negative value or an all-zero pattern disables
/// dashing per SVG, as if stroke-dasharray were none. So does a pattern of more than
/// \ref StrokeStyle::kMaxDashEntries entries, a guardrail against pathological allocations: real
/// arrays are rarely longer than ~16 entries.
bool IsUsableDashArray(const std::vector<double>& rawDashes) {
  double sum = 0.0;
  for (double v : rawDashes) {
    if (v < 0.0) {
      return false;
    }
    sum += v;
  }
  return sum > 0.0 && std::isfinite(sum) && rawDashes.size() <= StrokeStyle::kMaxDashEntries;
}

/// Resolve the effective (repeat-doubled) dash pattern and the normalized
/// dash offset. The returned pattern's total length is strictly positive
/// (callers should check the result is non-empty). All input sanity cases
/// (negative values, all-zero values, pathLength scaling) are handled here.
///
/// \p rawDashes is the raw stroke-dasharray.
/// \p dashOffset is the raw stroke-dashoffset.
/// \p totalPathArc is the total arc length of the ENTIRE path (sum of all
///   subpath lengths). This is the reference length used together with
///   \p pathLength to compute the spec's dash-scaling ratio; per SVG2
///   pathLength refers to the whole path, so multi-subpath strokes must
///   share one scale factor rather than rescaling per subpath.
/// \p pathLength is the SVG pathLength attribute (0 means unused).
std::optional<ResolvedDashPattern> resolveDashPattern(const std::vector<double>& rawDashes,
                                                      double dashOffset, double totalPathArc,
                                                      double pathLength) {
  if (!IsUsableDashArray(rawDashes)) {
    return std::nullopt;
  }

  ResolvedDashPattern result;
  result.lengths.reserve(rawDashes.size() * 2);
  result.lengths.assign(rawDashes.begin(), rawDashes.end());
  // Per SVG spec: if the array has an odd length, it is doubled.
  if ((result.lengths.size() & 1u) != 0u) {
    const size_t half = result.lengths.size();
    for (size_t i = 0; i < half; ++i) {
      result.lengths.push_back(result.lengths[i]);
    }
  }

  // Apply pathLength scaling. When pathLength is set, dash distances are
  // expressed relative to pathLength (the author-declared total length of
  // the ENTIRE path), so we scale by totalPathArc/pathLength. The same
  // scale factor applies to every subpath - otherwise, multi-subpath
  // strokes would get inconsistent dash sizes. Per SVG2 §12.2 ("moving
  // along a path", stroke-dasharray + pathLength).
  double effectiveOffset = dashOffset;
  if (pathLength > 0.0 && totalPathArc > 0.0) {
    const double scale = totalPathArc / pathLength;
    for (double& v : result.lengths) {
      v *= scale;
    }
    effectiveOffset *= scale;
  }

  // Recompute total after scaling.
  result.totalLength = 0.0;
  for (double v : result.lengths) {
    result.totalLength += v;
  }
  if (result.totalLength <= 0.0 || !std::isfinite(result.totalLength)) {
    return std::nullopt;
  }

  // Normalize the offset into [0, totalLength). Negative offsets wrap
  // backward. std::fmod can return a negative value for negative input.
  double phase = std::fmod(effectiveOffset, result.totalLength);
  if (phase < 0.0) {
    phase += result.totalLength;
  }
  result.startPhase = phase;
  result.pointHasDash = PointHasDash(result);
  return result;
}

enum class DashedStrokeResult {
  Emitted,
  FallbackToSolid,
  Rejected,
};

class DashPatternWorkBudget {
public:
  static constexpr std::size_t kMaximumIterations = 4 * 65536;

  bool consume(std::size_t amount = 1) {
    if (amount > kMaximumIterations - iterations_) {
      return false;
    }
    iterations_ += amount;
    return true;
  }

private:
  std::size_t iterations_ = 0;
};

/** Cumulative arc-length index for one flattened subpath. */
class FlatSubpathArcIndex {
public:
  static std::optional<FlatSubpathArcIndex> Build(const FlatSubpath& subpath,
                                                  DashPatternWorkBudget& workBudget) {
    const std::size_t segmentCount = subpath.points.empty() ? 0 : subpath.points.size() - 1;
    if (!workBudget.consume(segmentCount)) {
      return std::nullopt;
    }

    FlatSubpathArcIndex result(subpath);
    result.cumulativeLengths_.reserve(subpath.points.size());
    result.cumulativeLengths_.push_back(0.0);
    for (std::size_t i = 0; i < segmentCount; ++i) {
      const double segmentLength = (subpath.points[i + 1] - subpath.points[i]).length();
      const double next = result.cumulativeLengths_.back() + segmentLength;
      if (!std::isfinite(next)) {
        return std::nullopt;
      }
      result.cumulativeLengths_.push_back(next);
    }
    return result;
  }

  double totalLength() const {
    return cumulativeLengths_.empty() ? 0.0 : cumulativeLengths_.back();
  }

  Vector2d pointAt(double distance) const {
    const auto segment = segmentAt(distance);
    if (!segment.has_value()) {
      return subpath_.points.empty() ? Vector2d() : subpath_.points.back();
    }
    const double start = cumulativeLengths_[*segment];
    const double length = cumulativeLengths_[*segment + 1] - start;
    const double t = std::clamp((distance - start) / length, 0.0, 1.0);
    return subpath_.points[*segment] +
           (subpath_.points[*segment + 1] - subpath_.points[*segment]) * t;
  }

  Vector2d tangentAt(double distance) const {
    const auto segment = segmentAt(distance);
    return segment.has_value() ? subpath_.points[*segment + 1] - subpath_.points[*segment]
                               : Vector2d();
  }

  FlatSubpath extractRange(double startDistance, double endDistance) const {
    FlatSubpath result;
    if (subpath_.points.size() < 2 || endDistance <= startDistance ||
        startDistance >= totalLength()) {
      return result;
    }

    const auto firstEnd = std::upper_bound(cumulativeLengths_.begin(), cumulativeLengths_.end(),
                                           std::max(startDistance, 0.0));
    if (firstEnd == cumulativeLengths_.end()) {
      return result;
    }

    std::size_t segment = static_cast<std::size_t>(firstEnd - cumulativeLengths_.begin() - 1);
    for (; segment + 1 < subpath_.points.size() && cumulativeLengths_[segment] < endDistance;
         ++segment) {
      const double segmentStart = cumulativeLengths_[segment];
      const double segmentLength = cumulativeLengths_[segment + 1] - segmentStart;
      const bool endInsideCurve = subpath_.insideCurve[segment + 1];
      if (segmentLength <= 0.0) {
        result.mergeIntoLastPoint(endInsideCurve);
        continue;
      }

      const double tStart = std::clamp((startDistance - segmentStart) / segmentLength, 0.0, 1.0);
      const double tEnd = std::clamp((endDistance - segmentStart) / segmentLength, 0.0, 1.0);
      const Vector2d& a = subpath_.points[segment];
      const Vector2d& b = subpath_.points[segment + 1];
      if (result.points.empty()) {
        result.addPoint(a + (b - a) * tStart, /*isInsideCurve=*/false);
      }
      const Vector2d endPoint = a + (b - a) * tEnd;
      if (result.points.back().distanceSquared(endPoint) > 1e-24) {
        result.addPoint(endPoint, endInsideCurve);
      } else {
        result.mergeIntoLastPoint(endInsideCurve);
      }
      if (tEnd < 1.0) {
        break;
      }
    }
    return result;
  }

private:
  explicit FlatSubpathArcIndex(const FlatSubpath& subpath) : subpath_(subpath) {}

  std::optional<std::size_t> segmentAt(double distance) const {
    if (subpath_.points.size() < 2 || totalLength() <= 0.0) {
      return std::nullopt;
    }

    const double clamped = std::clamp(distance, 0.0, totalLength());
    auto segmentEnd =
        clamped < totalLength()
            ? std::upper_bound(cumulativeLengths_.begin(), cumulativeLengths_.end(), clamped)
            : std::lower_bound(cumulativeLengths_.begin() + 1, cumulativeLengths_.end(), clamped);
    if (segmentEnd == cumulativeLengths_.end()) {
      return std::nullopt;
    }
    return static_cast<std::size_t>(segmentEnd - cumulativeLengths_.begin() - 1);
  }

  const FlatSubpath& subpath_;
  std::vector<double> cumulativeLengths_;
};

/// Inputs shared by every dash stroked from one subpath.
struct DashStrokeTarget {
  const StrokeStyle& style;             //!< Stroke style applied to each dash.
  double flattenTolerance;              //!< Chord tolerance for round caps and dots.
  const FlatSubpathArcIndex& arcIndex;  //!< Arc-length index of the dashed subpath.
  PathBuilder& builder;                 //!< Destination of the stroked dashes.
};

/// Pattern entry that covers the start of the subpath, and the length left in that entry.
struct DashPatternStart {
  size_t index = 0;               //!< Index into \ref ResolvedDashPattern::lengths.
  double remainingInEntry = 0.0;  //!< Length of that entry left at arc length zero.
};

/// Finds the pattern entry covering \ref ResolvedDashPattern::startPhase, the pattern position
/// at arc length zero, or nullopt when \p workBudget runs out.
std::optional<DashPatternStart> FindDashPatternStart(const ResolvedDashPattern& pattern,
                                                     DashPatternWorkBudget& workBudget) {
  const double patternPos = pattern.startPhase;
  const double boundaryEpsilon = std::max(1.0, pattern.totalLength) * 1e-12;
  double acc = 0.0;
  size_t idx = 0;
  for (size_t i = 0; i < pattern.lengths.size(); ++i) {
    if (!workBudget.consume()) {
      return std::nullopt;
    }
    const double entryLength = pattern.lengths[i];
    if ((entryLength == 0.0 && std::abs(patternPos - acc) <= boundaryEpsilon) ||
        patternPos < acc + entryLength) {
      idx = i;
      break;
    }
    acc += entryLength;
  }
  return DashPatternStart{idx, pattern.lengths[idx] - (patternPos - acc)};
}

/// Walks a dash pattern along one subpath, one pattern entry per step, and strokes each ON
/// interval as its own open subpath with its own pair of caps.
class DashPatternWalk {
public:
  DashPatternWalk(const DashStrokeTarget& target, const ResolvedDashPattern& pattern,
                  const DashPatternStart& start)
      : target_(target),
        pattern_(pattern),
        index_(start.index),
        remainingInEntry_(start.remainingInEntry) {}

  /// Arc length where the next pattern entry begins.
  double cursor() const { return cursor_; }

  /// Consumes one pattern entry, returning a final result when the walk must stop.
  std::optional<DashedStrokeResult> advance(double totalArc) {
    const double entryLength =
        remainingInEntry_ > 0.0 ? remainingInEntry_ : pattern_.lengths[index_];
    const bool isOn = index_ % 2u == 0u;
    // Only the first entry resumes partway through.
    remainingInEntry_ = 0.0;
    index_ = (index_ + 1u) % pattern_.lengths.size();
    if (entryLength <= 0.0) {
      return advanceZeroLength(isOn);
    }
    iterationsWithoutProgress_ = 0;
    const double next = cursor_ + entryLength;
    if (!std::isfinite(next) || next <= cursor_) {
      return DashedStrokeResult::Rejected;
    }
    if (isOn) {
      if (!countDash()) {
        return DashedStrokeResult::Emitted;
      }
      // Truncate the dash at `totalArc` for both closed and open
      // subpaths. For closed subpaths, the first dash emitted by the
      // loop (at `cursor == 0`) already covers the head-of-path
      // region, so wrapping the final dash across the seam would
      // produce two overlapping stroke polygons at arc [0, next -
      // totalArc]. The resulting dashed path has multiple subpaths
      // and is rendered with EvenOdd (see
      // `RendererGeode::drawPath`'s subpath-count heuristic), so the
      // overlap cancels out to a visible GAP at the seam - the
      // symptom on resvg's `stroke-dasharray/even-count` where the
      // wrap dash appears as two disconnected arcs with a butt-cap
      // notch at angle 0°. Truncating at `totalArc` and letting the
      // first dash cover the head region matches tiny-skia's
      // behavior and produces the expected continuous visual.
      strokeRange(cursor_, std::min(next, totalArc));
    }
    cursor_ = next;
    return std::nullopt;
  }

private:
  /// A zero-length ON dash is invisible with butt caps, but round and square caps produce a
  /// circle or square centered at the current path position. A degenerate two-point subpath gets
  /// the zero-length-subpath cap handling of strokeSubpath without advancing the cursor.
  std::optional<DashedStrokeResult> advanceZeroLength(bool isOn) {
    if (isOn && target_.style.cap != LineCap::Butt) {
      if (!countDash()) {
        return DashedStrokeResult::Emitted;
      }
      FlatSubpath dash;
      const Vector2d point = target_.arcIndex.pointAt(cursor_);
      dash.addPoint(point, /*isInsideCurve=*/false);
      dash.addPoint(point, /*isInsideCurve=*/false);
      dash.zeroLengthTangent = target_.arcIndex.tangentAt(cursor_);
      strokeSubpath(dash, target_.style, target_.flattenTolerance, target_.builder);
    }
    // A full cycle of zero-length entries cannot advance the cursor, so stop rather than loop.
    // The resolver guarantees a positive pattern length, so a full cycle plus slack suffices.
    if (++iterationsWithoutProgress_ >= pattern_.lengths.size() + 2) {
      return DashedStrokeResult::Rejected;
    }
    return std::nullopt;
  }

  /// Strokes the dash covering arc lengths [@p start, @p end].
  void strokeRange(double start, double end) {
    FlatSubpath dash = target_.arcIndex.extractRange(start, end);
    if (dash.points.size() >= 2) {
      strokeSubpath(dash, target_.style, target_.flattenTolerance, target_.builder);
    }
  }

  /// Counts one more dash, returning false once a subpath exceeds the dash limit. More dashes
  /// than this on one subpath come from a pathological or crafted dash array.
  bool countDash() {
    constexpr size_t kMaxDashes = 65536;
    return ++dashesEmitted_ <= kMaxDashes;
  }

  const DashStrokeTarget& target_;
  const ResolvedDashPattern& pattern_;
  size_t index_;
  double remainingInEntry_;
  double cursor_ = 0.0;
  size_t dashesEmitted_ = 0;
  size_t iterationsWithoutProgress_ = 0;
};

/// Dash a single subpath and emit its stroked dashes to the builder.
///
/// A positive dash offset shifts the pattern forward relative to the path, so arc length zero
/// sits at pattern position \ref ResolvedDashPattern::startPhase. The walk covers arc lengths
/// [0, totalArc] and clips dashes that run past the end.
DashedStrokeResult strokeDashedSubpath(const DashStrokeTarget& target,
                                       const ResolvedDashPattern& pattern,
                                       DashPatternWorkBudget& workBudget) {
  const double totalArc = target.arcIndex.totalLength();
  if (totalArc <= 0.0) {
    return pattern.pointHasDash ? DashedStrokeResult::FallbackToSolid : DashedStrokeResult::Emitted;
  }
  const std::optional<DashPatternStart> start = FindDashPatternStart(pattern, workBudget);
  if (!start.has_value()) {
    return DashedStrokeResult::Rejected;
  }
  DashPatternWalk walk(target, pattern, *start);
  while (walk.cursor() < totalArc && !target.builder.exceededMaximumPoints()) {
    if (!workBudget.consume()) {
      return DashedStrokeResult::Rejected;
    }
    if (const std::optional<DashedStrokeResult> result = walk.advance(totalArc)) {
      return *result;
    }
  }
  return DashedStrokeResult::Emitted;
}

std::size_t CountSubpathPoints(std::span<const FlatSubpath> subpaths) {
  std::size_t result = 0;
  for (const FlatSubpath& subpath : subpaths) {
    result += subpath.points.size();
  }
  return result;
}

std::optional<std::vector<FlatSubpathArcIndex>> BuildDashArcIndexes(
    std::span<const FlatSubpath> subpaths, bool hasDashes, double& totalPathArc,
    DashPatternWorkBudget& workBudget) {
  std::vector<FlatSubpathArcIndex> result;
  if (!hasDashes) {
    return result;
  }
  // SVG pathLength scales the entire path, so every subpath must share one total arc length.
  result.reserve(subpaths.size());
  for (const FlatSubpath& subpath : subpaths) {
    auto arcIndex = FlatSubpathArcIndex::Build(subpath, workBudget);
    if (!arcIndex.has_value() ||
        arcIndex->totalLength() > std::numeric_limits<double>::max() - totalPathArc) {
      return std::nullopt;
    }
    totalPathArc += arcIndex->totalLength();
    result.push_back(std::move(*arcIndex));
  }
  return result;
}

bool StrokePreparedSubpath(const FlatSubpath& subpath, const StrokeStyle& style,
                           double flattenTolerance, const FlatSubpathArcIndex* arcIndex,
                           const std::optional<ResolvedDashPattern>& dashPattern,
                           DashPatternWorkBudget& workBudget, PathBuilder& builder) {
  if (dashPattern.has_value()) {
    const DashedStrokeResult result = strokeDashedSubpath(
        {style, flattenTolerance, *arcIndex, builder}, *dashPattern, workBudget);
    if (result == DashedStrokeResult::Emitted) {
      return !builder.exceededMaximumPoints();
    }
    if (result == DashedStrokeResult::Rejected) {
      return false;
    }
  }
  strokeSubpath(subpath, style, flattenTolerance, builder);
  return !builder.exceededMaximumPoints();
}

/// Returns the first non-zero segment tangent of \p subpath, or zero if the subpath has no length.
Vector2d SubpathStartTangent(const FlatSubpath& subpath) {
  constexpr double kDegenerateSquared = 1e-20;
  for (std::size_t i = 0; i + 1 < subpath.points.size(); ++i) {
    const Vector2d delta = subpath.points[i + 1] - subpath.points[i];
    if (delta.lengthSquared() > kDegenerateSquared) {
      return delta;
    }
  }
  return Vector2d::Zero();
}

/// Returns the last non-zero segment tangent of \p subpath, or zero if the subpath has no length.
Vector2d SubpathEndTangent(const FlatSubpath& subpath) {
  constexpr double kDegenerateSquared = 1e-20;
  for (std::size_t i = subpath.points.size(); i >= 2; --i) {
    const Vector2d delta = subpath.points[i - 1] - subpath.points[i - 2];
    if (delta.lengthSquared() > kDegenerateSquared) {
      return delta;
    }
  }
  return Vector2d::Zero();
}

/// Populates zero-length subpath tangents per SVG 2 section 9.4 (Path Directionality):
/// use the end direction of the closest preceding non-zero subpath, or if none precedes it,
/// the start direction of the closest following non-zero subpath.
void PopulateZeroLengthSubpathTangents(std::span<FlatSubpath> subpaths) {
  std::vector<Vector2d> startTangents(subpaths.size());
  std::vector<Vector2d> endTangents(subpaths.size());
  for (std::size_t i = 0; i < subpaths.size(); ++i) {
    startTangents[i] = SubpathStartTangent(subpaths[i]);
    endTangents[i] = SubpathEndTangent(subpaths[i]);
  }

  // Forward pass: inherit the end direction of the closest preceding non-zero subpath.
  Vector2d lastEndTangent = Vector2d::Zero();
  for (std::size_t i = 0; i < subpaths.size(); ++i) {
    if (startTangents[i].lengthSquared() > 0.0) {
      lastEndTangent = endTangents[i];
    } else if (subpaths[i].points.size() >= 2 && lastEndTangent.lengthSquared() > 0.0) {
      subpaths[i].zeroLengthTangent = lastEndTangent;
    }
  }

  // Backward pass: for leading zero-length subpaths, inherit the start direction of the closest
  // following non-zero subpath.
  Vector2d nextStartTangent = Vector2d::Zero();
  for (std::size_t i = subpaths.size(); i > 0; --i) {
    const std::size_t idx = i - 1;
    if (startTangents[idx].lengthSquared() > 0.0) {
      nextStartTangent = startTangents[idx];
    } else if (subpaths[idx].points.size() >= 2 &&
               subpaths[idx].zeroLengthTangent.lengthSquared() == 0.0 &&
               nextStartTangent.lengthSquared() > 0.0) {
      subpaths[idx].zeroLengthTangent = nextStartTangent;
    }
  }
}

Path BuildStrokeOutline(const Path& originalPath, std::vector<FlatSubpath>& subpaths,
                        std::size_t maximumOutputPoints, const StrokeStyle& style,
                        double flattenTolerance, bool& refused) {
  refused = false;
  computeCurveBoundaryOverrides(originalPath, subpaths);
  PopulateZeroLengthSubpathTangents(subpaths);

  PathBuilder builder(maximumOutputPoints);
  const bool hasDashes = !style.dashArray.empty();
  double totalPathArc = 0.0;
  DashPatternWorkBudget dashWorkBudget;
  auto dashArcIndexes = BuildDashArcIndexes(subpaths, hasDashes, totalPathArc, dashWorkBudget);
  if (!dashArcIndexes.has_value()) {
    refused = true;
    return Path();
  }
  const std::optional<ResolvedDashPattern> dashPattern =
      hasDashes
          ? resolveDashPattern(style.dashArray, style.dashOffset, totalPathArc, style.pathLength)
          : std::nullopt;
  for (std::size_t i = 0; i < subpaths.size(); ++i) {
    const FlatSubpathArcIndex* arcIndex = hasDashes ? &(*dashArcIndexes)[i] : nullptr;
    if (!StrokePreparedSubpath(subpaths[i], style, flattenTolerance, arcIndex, dashPattern,
                               dashWorkBudget, builder)) {
      refused = true;
      return Path();
    }
  }
  return builder.build();
}

enum class ArcDisposition : uint8_t { NoOp, Line, Cubic };

struct ArcFrame {
  Vector2d radius;
  Vector2d centerNoRotation;
  Vector2d center;
  Vector2d direction;
  Vector2d majorAxis;
};

struct ArcAngles {
  double start = 0.0;
  double delta = 0.0;
};

struct ArcParameters {
  ArcDisposition disposition = ArcDisposition::NoOp;
  Vector2d radius;
  Vector2d center;
  Vector2d direction;
  double startAngle = 0.0;
  double deltaAngle = 0.0;
  std::size_t segmentCount = 0;
};

struct ArcCubicSegment {
  Vector2d control0;
  Vector2d control1;
  Vector2d end;
};

ArcDisposition ClassifyArc(const Vector2d& start, const Vector2d& radius, double rotationRadians,
                           const Vector2d& end) {
  constexpr double kDistanceSqEpsilon = 1e-14;
  if (!IsFiniteVector(start) || !IsFiniteVector(radius) || !std::isfinite(rotationRadians) ||
      !IsFiniteVector(end)) {
    return IsFiniteVector(end) ? ArcDisposition::Line : ArcDisposition::NoOp;
  }
  if (NearZero(start.distanceSquared(end), kDistanceSqEpsilon)) {
    return ArcDisposition::NoOp;
  }
  if (NearZero(radius.x) || NearZero(radius.y)) {
    return ArcDisposition::Line;
  }
  return ArcDisposition::Cubic;
}

std::optional<Vector2d> CorrectArcRadii(const Vector2d& majorAxis, const Vector2d& radius) {
  const Vector2d absoluteRadius(Abs(radius.x), Abs(radius.y));
  const double lambda = (majorAxis.x * majorAxis.x) / (absoluteRadius.x * absoluteRadius.x) +
                        (majorAxis.y * majorAxis.y) / (absoluteRadius.y * absoluteRadius.y);
  const Vector2d correctedRadius =
      (lambda > 1.0) ? absoluteRadius * std::sqrt(lambda) : absoluteRadius;
  if (!std::isfinite(lambda) || !IsFiniteVector(correctedRadius)) {
    return std::nullopt;
  }
  return correctedRadius;
}

std::optional<std::pair<Vector2d, Vector2d>> ComputeArcCenter(
    const Vector2d& start, const Vector2d& end, const Vector2d& majorAxis, const Vector2d& radius,
    double cosRotation, double sinRotation, bool largeArc, bool sweep) {
  double k = radius.x * radius.x * majorAxis.y * majorAxis.y +
             radius.y * radius.y * majorAxis.x * majorAxis.x;
  if (!std::isfinite(k) || NearZero(k)) {
    return std::nullopt;
  }
  k = std::sqrt(Abs((radius.x * radius.x * radius.y * radius.y) / k - 1.0));
  if (!std::isfinite(k)) {
    return std::nullopt;
  }
  if (sweep == largeArc) {
    k = -k;
  }
  const Vector2d centerNoRotation(k * radius.x * majorAxis.y / radius.y,
                                  -k * radius.y * majorAxis.x / radius.x);
  const Vector2d center = centerNoRotation.rotate(cosRotation, sinRotation) + (start + end) * 0.5;
  if (!IsFiniteVector(centerNoRotation) || !IsFiniteVector(center)) {
    return std::nullopt;
  }
  return std::pair(centerNoRotation, center);
}

std::optional<ArcFrame> ComputeArcFrame(const Vector2d& start, const Vector2d& radius,
                                        double rotationRadians, const Vector2d& end, bool largeArc,
                                        bool sweep) {
  const double sinRotation = std::sin(rotationRadians);
  const double cosRotation = std::cos(rotationRadians);
  const Vector2d extent = (start - end) * 0.5;
  const Vector2d majorAxis = extent.rotate(cosRotation, -sinRotation);
  if (!IsFiniteVector(extent) || !IsFiniteVector(majorAxis)) {
    return std::nullopt;
  }
  const auto correctedRadius = CorrectArcRadii(majorAxis, radius);
  if (!correctedRadius.has_value()) {
    return std::nullopt;
  }
  const auto center = ComputeArcCenter(start, end, majorAxis, *correctedRadius, cosRotation,
                                       sinRotation, largeArc, sweep);
  if (!center.has_value()) {
    return std::nullopt;
  }
  return ArcFrame{*correctedRadius, center->first, center->second,
                  Vector2d(cosRotation, sinRotation), majorAxis};
}

std::optional<double> ComputeArcStartAngle(const Vector2d& internalStart) {
  const double length = internalStart.length();
  if (!std::isfinite(length) || NearZero(length)) {
    return std::nullopt;
  }
  const double angle =
      std::acos(Clamp(internalStart.x / length, -1.0, 1.0)) * (internalStart.y < 0.0 ? -1.0 : 1.0);
  return std::isfinite(angle) ? std::optional(angle) : std::nullopt;
}

std::optional<double> ComputeArcDeltaAngle(const Vector2d& internalStart,
                                           const Vector2d& internalEnd, bool sweep) {
  const double crossLength = std::sqrt(internalStart.lengthSquared() * internalEnd.lengthSquared());
  if (!std::isfinite(crossLength) || NearZero(crossLength)) {
    return std::nullopt;
  }
  double delta = std::acos(Clamp(internalStart.dot(internalEnd) / crossLength, -1.0, 1.0));
  if (internalStart.x * internalEnd.y - internalEnd.x * internalStart.y < 0.0) {
    delta = -delta;
  }
  if (sweep && delta < 0.0) {
    delta += MathConstants<double>::kPi * 2.0;
  } else if (!sweep && delta > 0.0) {
    delta -= MathConstants<double>::kPi * 2.0;
  }
  return delta;
}

std::optional<ArcAngles> ComputeArcAngles(const ArcFrame& frame, bool sweep) {
  const Vector2d internalStart = (frame.majorAxis - frame.centerNoRotation) / frame.radius;
  const Vector2d internalEnd = (-frame.majorAxis - frame.centerNoRotation) / frame.radius;
  if (!IsFiniteVector(internalStart) || !IsFiniteVector(internalEnd)) {
    return std::nullopt;
  }
  const auto start = ComputeArcStartAngle(internalStart);
  if (!start.has_value()) {
    return std::nullopt;
  }
  const auto delta = ComputeArcDeltaAngle(internalStart, internalEnd, sweep);
  if (!delta.has_value()) {
    return std::nullopt;
  }
  return ArcAngles{*start, *delta};
}

std::optional<std::size_t> ComputeArcSegmentCount(double deltaAngle) {
  constexpr std::size_t kMaximumArcSegments = 8;
  const double segmentCount =
      std::ceil(Abs(deltaAngle / (MathConstants<double>::kPi * 0.5 + 0.001)));
  if (!std::isfinite(deltaAngle) || !std::isfinite(segmentCount) || segmentCount < 1.0 ||
      segmentCount > static_cast<double>(kMaximumArcSegments)) {
    return std::nullopt;
  }
  return static_cast<std::size_t>(segmentCount);
}

ArcParameters ResolveArcParameters(const Vector2d& start, const Vector2d& radius,
                                   double rotationRadians, bool largeArc, bool sweep,
                                   const Vector2d& end) {
  // SVG arc decomposition follows Appendix F.6 of the implementation notes.
  const ArcDisposition disposition = ClassifyArc(start, radius, rotationRadians, end);
  if (disposition != ArcDisposition::Cubic) {
    return ArcParameters{.disposition = disposition};
  }
  const auto frame = ComputeArcFrame(start, radius, rotationRadians, end, largeArc, sweep);
  if (!frame.has_value()) {
    return ArcParameters{.disposition = ArcDisposition::Line};
  }
  const auto angles = ComputeArcAngles(*frame, sweep);
  if (!angles.has_value()) {
    return ArcParameters{.disposition = ArcDisposition::Line};
  }
  const auto segmentCount = ComputeArcSegmentCount(angles->delta);
  if (!segmentCount.has_value()) {
    return ArcParameters{.disposition = ArcDisposition::Line};
  }
  return ArcParameters{ArcDisposition::Cubic, frame->radius, frame->center, frame->direction,
                       angles->start,         angles->delta, *segmentCount};
}

std::optional<ArcCubicSegment> ComputeArcCubicSegment(const ArcParameters& arc, std::size_t index) {
  const double thetaIncrement = arc.deltaAngle / static_cast<double>(arc.segmentCount);
  const double startAngle = arc.startAngle + static_cast<double>(index) * thetaIncrement;
  const double endAngle = arc.startAngle + static_cast<double>(index + 1) * thetaIncrement;
  const double halfTheta = 0.5 * (endAngle - startAngle);
  const double sinHalfHalf = std::sin(halfTheta * 0.5);
  const double t = (8.0 / 3.0) * sinHalfHalf * sinHalfHalf / std::sin(halfTheta);

  const double cosStart = std::cos(startAngle);
  const double sinStart = std::sin(startAngle);
  const Vector2d p0 = arc.radius * Vector2d(cosStart - t * sinStart, sinStart + t * cosStart);
  const double cosEnd = std::cos(endAngle);
  const double sinEnd = std::sin(endAngle);
  const Vector2d p2 = arc.radius * Vector2d(cosEnd, sinEnd);
  const Vector2d p1 = p2 + arc.radius * Vector2d(t * sinEnd, -t * cosEnd);

  const ArcCubicSegment result{arc.center + p0.rotate(arc.direction.x, arc.direction.y),
                               arc.center + p1.rotate(arc.direction.x, arc.direction.y),
                               arc.center + p2.rotate(arc.direction.x, arc.direction.y)};
  if (!std::isfinite(t) || !IsFiniteVector(result.control0) || !IsFiniteVector(result.control1) ||
      !IsFiniteVector(result.end)) {
    return std::nullopt;
  }
  return result;
}

}  // namespace

bool Path::hasCurveShorterThan(double length) const {
  for (size_t i = 0; i < commands_.size(); ++i) {
    const Command& command = commands_[i];
    const Vector2d* const point = points_.data() + command.pointIndex;
    if (command.verb == Verb::QuadTo) {
      if (controlPolygonLength({startPointOfCommand(commands_, points_, i), point[0], point[1]}) <
          length) {
        return true;
      }
    } else if (command.verb == Verb::CurveTo) {
      if (controlPolygonLength({startPointOfCommand(commands_, points_, i), point[0], point[1],
                                point[2]}) < length) {
        return true;
      }
    }
  }
  return false;
}

namespace {

bool HasValidStrokeInputs(const StrokeStyle& style, double flattenTolerance) {
  return style.width > 0.0 && std::isfinite(style.width) && flattenTolerance > 0.0 &&
         std::isfinite(flattenTolerance);
}

void SetOptionalFlag(bool* flag, bool value) {
  if (flag != nullptr) {
    *flag = value;
  }
}

}  // namespace

Path Path::strokeToFill(const StrokeStyle& style, double flattenTolerance, bool* usedCoarserOutline,
                        bool* outlineRefused) const {
  SetOptionalFlag(usedCoarserOutline, false);
  SetOptionalFlag(outlineRefused, false);
  if (commands_.empty() || !HasValidStrokeInputs(style, flattenTolerance)) {
    return Path();
  }

  const double halfWidth = style.width * 0.5;
  bool refused = false;
  Path outline = strokeFlattened(style, flattenTolerance, halfWidth, refused);
  if (outline.empty() && refused && hasCurveShorterThan(halfWidth)) {
    // A path with very many small curves can exceed the point budget with the finer tolerance that
    // they get. A coarser outline is better than none.
    outline = strokeFlattened(style, flattenTolerance, /*curveHalfWidth=*/0.0, refused);
    SetOptionalFlag(usedCoarserOutline, !outline.empty());
  }
  SetOptionalFlag(outlineRefused, outline.empty() && refused);
  return outline;
}

Path Path::strokeFlattened(const StrokeStyle& style, double flattenTolerance, double curveHalfWidth,
                           bool& refused) const {
  refused = false;
  // Step 1: Flatten curves to line segments under the same aggregate geometry budget used by
  // extraction and outline generation. Without this cap, each cubic can expand to 1024 points
  // before the output builder has a chance to reject the stroke.
  PathBuilder flattenBuilder(kMaximumStrokeOutputPoints);
  std::vector<bool> endsInsideCurve;
  if (!flattenInto(flattenBuilder, flattenTolerance, curveHalfWidth, &endsInsideCurve)) {
    refused = true;
    return Path();
  }
  const Path flattened = flattenBuilder.build();
  if (flattened.points().size() >= kMaximumStrokeOutputPoints) {
    refused = true;
    return Path();
  }

  // Step 2: Extract subpaths.
  const std::size_t extractionBudget = kMaximumStrokeOutputPoints - flattened.points().size();
  auto maybeSubpaths = extractSubpaths(flattened, endsInsideCurve, extractionBudget);
  if (!maybeSubpaths.has_value()) {
    refused = true;
    return Path();
  }
  std::vector<FlatSubpath> subpaths = std::move(*maybeSubpaths);
  const std::size_t extractedPoints = CountSubpathPoints(subpaths);
  if (extractedPoints >= extractionBudget) {
    refused = true;
    return Path();
  }
  return BuildStrokeOutline(*this, subpaths, extractionBudget - extractedPoints, style,
                            flattenTolerance, refused);
}

// ============================================================================
// PathBuilder
// ============================================================================

PathBuilder& PathBuilder::moveTo(const Vector2d& point) {
  if (!canAppendPoints(1)) {
    return *this;
  }
  moveToPointIndex_ = static_cast<uint32_t>(path_.points_.size());
  path_.commands_.push_back({Path::Verb::MoveTo, moveToPointIndex_});
  path_.points_.push_back(point);
  lastMoveTo_ = point;
  hasMoveTo_ = true;
  return *this;
}

PathBuilder& PathBuilder::lineTo(const Vector2d& point) {
  ensureMoveTo();
  if (!canAppendPoints(1)) {
    return *this;
  }
  path_.commands_.push_back({Path::Verb::LineTo, static_cast<uint32_t>(path_.points_.size())});
  path_.points_.push_back(point);
  return *this;
}

PathBuilder& PathBuilder::quadTo(const Vector2d& control, const Vector2d& end) {
  ensureMoveTo();
  if (!canAppendPoints(2)) {
    return *this;
  }
  path_.commands_.push_back({Path::Verb::QuadTo, static_cast<uint32_t>(path_.points_.size())});
  path_.points_.push_back(control);
  path_.points_.push_back(end);
  return *this;
}

PathBuilder& PathBuilder::curveTo(const Vector2d& c1, const Vector2d& c2, const Vector2d& end) {
  ensureMoveTo();
  if (!canAppendPoints(3)) {
    return *this;
  }
  path_.commands_.push_back({Path::Verb::CurveTo, static_cast<uint32_t>(path_.points_.size())});
  path_.points_.push_back(c1);
  path_.points_.push_back(c2);
  path_.points_.push_back(end);
  return *this;
}

PathBuilder& PathBuilder::arcTo(const Vector2d& radius, double rotationRadians, bool largeArc,
                                bool sweep, const Vector2d& end) {
  // After a closepath the arc starts at the last moveto, not at the last point. The moveto for a
  // new subpath is left to lineTo and curveTo, so that an arc that draws nothing adds nothing.
  const Vector2d start = hasMoveTo_ ? currentPoint() : lastMoveTo_;
  const ArcParameters arc =
      ResolveArcParameters(start, radius, rotationRadians, largeArc, sweep, end);
  if (arc.disposition == ArcDisposition::NoOp) {
    return *this;
  }
  if (arc.disposition == ArcDisposition::Line) {
    lineTo(end);
    return *this;
  }

  for (std::size_t i = 0; i < arc.segmentCount; ++i) {
    const auto segment = ComputeArcCubicSegment(arc, i);
    if (!segment.has_value()) {
      lineTo(end);
      return *this;
    }
    curveTo(segment->control0, segment->control1, segment->end);
    if (exceededMaximumPoints_) {
      return *this;
    }
    // Mark all intermediate arc segments so vertices() skips them for marker placement.
    if (i < arc.segmentCount - 1) {
      path_.commands_.back().isInternal = true;
    }
  }

  return *this;
}

PathBuilder& PathBuilder::closePath() {
  if (exceededMaximumPoints_) {
    return *this;
  }
  if (!hasMoveTo_) {
    // The subpath is closed already. Another command would change what readers of the path do with
    // it, such as stroking and path editing, so only count the repeat.
    if (!path_.commands_.empty()) {
      uint16_t& repeats = path_.commands_.back().repeatedCloses;
      if (repeats < std::numeric_limits<uint16_t>::max()) {
        ++repeats;
      }
    }
    return *this;
  }
  path_.commands_.push_back({Path::Verb::ClosePath, moveToPointIndex_});
  hasMoveTo_ = false;
  return *this;
}

PathBuilder& PathBuilder::addRect(const Box2d& rect) {
  moveTo(rect.topLeft);
  lineTo(Vector2d(rect.bottomRight.x, rect.topLeft.y));
  lineTo(rect.bottomRight);
  lineTo(Vector2d(rect.topLeft.x, rect.bottomRight.y));
  closePath();
  return *this;
}

PathBuilder& PathBuilder::addRoundedRect(const Box2d& rect, double rx, double ry) {
  // Clamp radii.
  rx = std::min(rx, rect.width() * 0.5);
  ry = std::min(ry, rect.height() * 0.5);

  if (rx <= 0.0 || ry <= 0.0) {
    return addRect(rect);
  }

  // Cubic Bézier approximation of quarter-circle: control point offset = radius * kappa.
  constexpr double kKappa = 0.5522847498;
  const double kx = rx * kKappa;
  const double ky = ry * kKappa;

  const double x0 = rect.topLeft.x;
  const double y0 = rect.topLeft.y;
  const double x1 = rect.bottomRight.x;
  const double y1 = rect.bottomRight.y;

  moveTo(Vector2d(x0 + rx, y0));
  lineTo(Vector2d(x1 - rx, y0));
  curveTo(Vector2d(x1 - rx + kx, y0), Vector2d(x1, y0 + ry - ky), Vector2d(x1, y0 + ry));
  lineTo(Vector2d(x1, y1 - ry));
  curveTo(Vector2d(x1, y1 - ry + ky), Vector2d(x1 - rx + kx, y1), Vector2d(x1 - rx, y1));
  lineTo(Vector2d(x0 + rx, y1));
  curveTo(Vector2d(x0 + rx - kx, y1), Vector2d(x0, y1 - ry + ky), Vector2d(x0, y1 - ry));
  lineTo(Vector2d(x0, y0 + ry));
  curveTo(Vector2d(x0, y0 + ry - ky), Vector2d(x0 + rx - kx, y0), Vector2d(x0 + rx, y0));
  // Like a circle, a rounded rect has two vertices at its start point (SVG 2 sections 10.1 and
  // 13.7.2). The end of the last corner is not one of its own.
  if (!exceededMaximumPoints_ && !path_.commands_.empty()) {
    path_.commands_.back().isInternal = true;
  }
  closePath();
  return *this;
}

PathBuilder& PathBuilder::addEllipse(const Box2d& bounds) {
  const Vector2d center = (bounds.topLeft + bounds.bottomRight) * 0.5;
  const Vector2d r = bounds.size() * 0.5;

  constexpr double kKappa = 0.5522847498;
  const double kx = r.x * kKappa;
  const double ky = r.y * kKappa;

  moveTo(Vector2d(center.x + r.x, center.y));
  curveTo(Vector2d(center.x + r.x, center.y + ky), Vector2d(center.x + kx, center.y + r.y),
          Vector2d(center.x, center.y + r.y));
  curveTo(Vector2d(center.x - kx, center.y + r.y), Vector2d(center.x - r.x, center.y + ky),
          Vector2d(center.x - r.x, center.y));
  curveTo(Vector2d(center.x - r.x, center.y - ky), Vector2d(center.x - kx, center.y - r.y),
          Vector2d(center.x, center.y - r.y));
  curveTo(Vector2d(center.x + kx, center.y - r.y), Vector2d(center.x + r.x, center.y - ky),
          Vector2d(center.x + r.x, center.y));
  // A circle or an ellipse has two vertices at its start point, the first and the last, although
  // its equivalent path ends with a zero-length closing line (SVG 2 sections 10.1 and 13.7.2).
  if (!exceededMaximumPoints_ && !path_.commands_.empty()) {
    path_.commands_.back().isInternal = true;
  }
  closePath();
  return *this;
}

PathBuilder& PathBuilder::addCircle(const Vector2d& center, double radius) {
  return addEllipse(Box2d(center - Vector2d(radius, radius), center + Vector2d(radius, radius)));
}

PathBuilder& PathBuilder::addPath(const Path& path) {
  for (const auto& cmd : path.commands_) {
    switch (cmd.verb) {
      case Path::Verb::MoveTo:
        // The command after an internal MoveTo adds it again.
        if (!cmd.isInternal) {
          moveTo(path.points_[cmd.pointIndex]);
        }
        break;
      case Path::Verb::LineTo: lineTo(path.points_[cmd.pointIndex]); break;
      case Path::Verb::QuadTo:
        quadTo(path.points_[cmd.pointIndex], path.points_[cmd.pointIndex + 1]);
        break;
      case Path::Verb::CurveTo:
        curveTo(path.points_[cmd.pointIndex], path.points_[cmd.pointIndex + 1],
                path.points_[cmd.pointIndex + 2]);
        break;
      case Path::Verb::ClosePath:
        closePath();
        for (uint16_t i = 0; i < cmd.repeatedCloses; ++i) {
          closePath();
        }
        break;
    }
  }
  return *this;
}

Vector2d PathBuilder::currentPoint() const {
  if (path_.points_.empty()) {
    return Vector2d();
  }
  return path_.points_.back();
}

Path PathBuilder::build() {
  Path result = std::move(path_);
  path_ = Path();
  lastMoveTo_ = Vector2d();
  moveToPointIndex_ = 0;
  hasMoveTo_ = false;
  exceededMaximumPoints_ = false;
  return result;
}

bool PathBuilder::canAppendPoints(std::size_t count) {
  if (exceededMaximumPoints_ || path_.points_.size() > maximumPoints_ ||
      count > maximumPoints_ - path_.points_.size()) {
    exceededMaximumPoints_ = true;
    return false;
  }
  return true;
}

void PathBuilder::ensureMoveTo() {
  if (!hasMoveTo_) {
    const bool afterClosePath = !path_.commands_.empty();
    moveTo(lastMoveTo_);
    if (hasMoveTo_) {
      path_.commands_.back().isInternal = afterClosePath;
    }
  }
}

}  // namespace donner
