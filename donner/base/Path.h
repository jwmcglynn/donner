#pragma once
/// @file

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <ostream>
#include <span>
#include <vector>

#include "donner/base/Box.h"
#include "donner/base/FillRule.h"
#include "donner/base/Transform.h"
#include "donner/base/Utils.h"
#include "donner/base/Vector2.h"

namespace donner {

/// Line cap style for stroke endpoints.
enum class LineCap : uint8_t {
  Butt,    ///< The stroke is squared off at the endpoint of the path.
  Round,   ///< The stroke is rounded at the endpoint of the path.
  Square,  ///< The stroke extends beyond the endpoint by half the stroke width and is squared off.
};

/// Ostream output operator for \ref LineCap.
inline std::ostream& operator<<(std::ostream& os, LineCap cap) {
  switch (cap) {
    case LineCap::Butt: return os << "Butt";
    case LineCap::Round: return os << "Round";
    case LineCap::Square: return os << "Square";
  }
  return os << "Unknown";
}

/// Line join style for stroke corners.
enum class LineJoin : uint8_t {
  Miter,  ///< The outer edges of the strokes are extended until they meet at a sharp point.
  Round,  ///< The corners of the stroke are rounded using a circular arc.
  Bevel,  ///< A triangular shape fills the area between the two stroked segments.
};

/// Ostream output operator for \ref LineJoin.
inline std::ostream& operator<<(std::ostream& os, LineJoin join) {
  switch (join) {
    case LineJoin::Miter: return os << "Miter";
    case LineJoin::Round: return os << "Round";
    case LineJoin::Bevel: return os << "Bevel";
  }
  return os << "Unknown";
}

/// Parameters for converting a stroked path to a filled outline.
struct StrokeStyle {
  /// Maximum dash entries accepted by \ref Path::strokeToFill before falling back to solid.
  static constexpr std::size_t kMaxDashEntries = 256;

  double width = 1.0;               ///< Stroke width.
  LineCap cap = LineCap::Butt;      ///< Line cap style for open subpath endpoints.
  LineJoin join = LineJoin::Miter;  ///< Line join style for corners between segments.
  double miterLimit = 4.0;          ///< Maximum miter length ratio (as per SVG stroke-miterlimit).

  /// Dash pattern lengths alternating on/off segments (SVG `stroke-dasharray`).
  /// Empty vector means solid stroke. If the vector has an odd number of
  /// entries, the pattern is implicitly doubled per the SVG spec.
  std::vector<double> dashArray;

  /// Initial phase offset along the dash pattern (SVG `stroke-dashoffset`).
  /// Positive values shift the dash pattern forward; negative values shift it
  /// backward. The phase wraps modulo the pattern length.
  double dashOffset = 0.0;

  /// SVG `pathLength` attribute. When non-zero, dasharray values and dashoffset
  /// are interpreted relative to this length rather than the actual path
  /// length, so all dash distances are scaled by `actualLength / pathLength`.
  /// Zero (the default) means use the actual path length unchanged.
  double pathLength = 0.0;

  /// Defaulted memberwise equality. Used as a cache key by the Geode
  /// stroke-encode cache: a cached `Path::strokeToFill` result is reused only
  /// when the source `StrokeStyle` still compares equal.
  bool operator==(const StrokeStyle& other) const = default;
};

class PathBuilder;

/**
 * Immutable 2D vector path.
 *
 * Once constructed via \ref PathBuilder, a Path is immutable and thread-safe. Paths are suitable
 * for caching in ECS components (e.g., GPU band data for the Geode renderer).
 *
 * Supports line segments, quadratic Bézier curves, and cubic Bézier curves.
 */
class Path {
public:
  /// Verb types describing how points are connected.
  enum class Verb : uint8_t {
    MoveTo,     ///< Start a new subpath. Consumes 1 point.
    LineTo,     ///< Straight line to a point. Consumes 1 point.
    QuadTo,     ///< Quadratic Bézier curve. Consumes 2 points (control, end).
    CurveTo,    ///< Cubic Bézier curve. Consumes 3 points (c1, c2, end).
    ClosePath,  ///< Close the current subpath. Consumes 0 points.
  };

  /// Ostream output operator for Verb.
  friend std::ostream& operator<<(std::ostream& os, Verb verb);

  /// A command in the path, pairing a verb with the index of its first point.
  struct Command {
    Verb verb;                ///< The verb type.
    uint32_t pointIndex;      ///< Index of the first point for this command in the points array.
    bool isInternal = false;  ///< True if the end point of this command is not a vertex of its own:
                              ///< for each cubic of a decomposed arc except the last, and for the
                              ///< last arc of an ellipse or a rounded rect, which ends where the
                              ///< shape starts. Also true for a MoveTo that \ref PathBuilder adds
                              ///< because a segment follows a ClosePath directly.
                              ///< \ref Path::vertices skips those points when placing markers.
    uint16_t repeatedCloses = 0;  ///< For a ClosePath, the number of closepath commands directly
                                  ///< after it, up to the largest value of the type. Each one
                                  ///< closes a subpath without a length, which only \ref
                                  ///< Path::vertices sees.

    /// Equality operator. Compares `verb` and `pointIndex`; `isInternal` and `repeatedCloses` are
    /// ignored.
    bool operator==(const Command& other) const {
      return verb == other.verb && pointIndex == other.pointIndex;
    }

    /// Ostream output operator.
    friend std::ostream& operator<<(std::ostream& os, const Command& command);
  };

  /**
   * Curve-flattening tolerance for callers that consume the flattened result in
   * the path's OWN coordinate space, such as hit testing and bounds
   * computation.
   *
   * Rendering code must NOT use this value. A renderer submits geometry in
   * document space and lets the device transform scale it, so a fixed
   * path-local tolerance is magnified by the view scale and turns curves into
   * visible polygons. Renderers derive their tolerance from the device
   * transform instead - see `donner::geode::StrokeFlattenToleranceFor`.
   */
  static constexpr double kLocalFlattenTolerance = 0.25;

  /// Maximum command visits and recursive subdivisions in one geometric query.
  static constexpr std::size_t kMaximumGeometryQueryWork = 1024 * 1024;

  /// Maximum points in one stroke's expanded outline. A stroke that would need more is refused,
  /// on every backend.
  static constexpr std::size_t kMaximumStrokeOutputPoints = 1024 * 1024;

  /// Maximum zero-based recursion depth used by adaptive arc-length subdivision.
  static constexpr int kMaximumArcLengthSubdivisionDepth = 19;

  /// Maximum zero-based recursion depth used by cubic hit-test subdivision.
  static constexpr int kMaximumHitTestSubdivisionDepth = 10;

  /// Maximum zero-based recursion depth used while flattening one curve.
  static constexpr int kMaximumFlattenSubdivisionDepth = 10;

  /// Maximum heap retained by one measured-path arc index.
  static constexpr std::size_t kMaximumMeasuredPathRetainedBytes = 32 * 1024 * 1024;

  /// Construct an empty path.
  Path() = default;

  // Copyable and movable.
  /// Copy constructor.
  Path(const Path&) = default;
  /// Move constructor.
  Path(Path&&) noexcept = default;
  /// Copy assignment operator.
  Path& operator=(const Path&) = default;
  /// Move assignment operator.
  Path& operator=(Path&&) noexcept = default;
  /// Destructor.
  ~Path() = default;

  /// @name Accessors
  /// @{

  /// Returns the points array.
  std::span<const Vector2d> points() const UTILS_LIFETIME_BOUND { return points_; }

  /// Returns the commands array.
  std::span<const Command> commands() const UTILS_LIFETIME_BOUND { return commands_; }

  /// Returns true if the path has no commands.
  bool empty() const { return commands_.empty(); }

  /// Returns the number of commands (verbs) in the path.
  size_t verbCount() const { return commands_.size(); }

  /// Dynamic bytes reserved by the path's command and point vectors, or nullopt on overflow.
  std::optional<std::size_t> retainedBytes() const {
    constexpr std::size_t kMaximum = std::numeric_limits<std::size_t>::max();
    if (commands_.capacity() > kMaximum / sizeof(Command)) {
      return std::nullopt;
    }
    const std::size_t commandBytes = commands_.capacity() * sizeof(Command);
    if (points_.capacity() > (kMaximum - commandBytes) / sizeof(Vector2d)) {
      return std::nullopt;
    }
    return commandBytes + points_.capacity() * sizeof(Vector2d);
  }

  /// @}

  /// @name Geometric queries
  /// @{

  /// Returns the axis-aligned bounding box of the path.
  Box2d bounds() const;

  /// Returns the bounding box of the path transformed by \p transform.
  Box2d transformedBounds(const Transform2d& transform) const;

  /**
   * Returns this path with every point mapped through \p transform.
   *
   * An affine transform maps Bézier control points exactly, so the verb sequence is preserved and
   * the result describes the same curves in the target space without flattening.
   *
   * @param transform Transform applied to every point.
   */
  Path transformed(const Transform2d& transform) const;

  /**
   * Returns true if the given point is inside this path's fill region.
   *
   * Uses a winding-number ray-casting algorithm. Open subpaths are closed implicitly, as filling
   * closes them. Points within 0.1 units of the path boundary are also considered inside. Returns
   * false if the query exceeds its work or subdivision limits.
   *
   * @param point Point to test.
   * @param fillRule Fill rule to use (NonZero or EvenOdd).
   */
  bool isInside(const Vector2d& point, FillRule fillRule = FillRule::NonZero) const;

  /**
   * Returns true if the given point is inside this path's fill region, counting points within
   * \p boundaryTolerance of the boundary as inside.
   *
   * Behaves like \ref isInside(const Vector2d&, FillRule) const, with the boundary distance given
   * explicitly in this path's coordinate space. Curves are subdivided until they are flat to within
   * that distance; a tolerance of zero flattens them to 0.001 instead. A tolerance so small that a
   * curve near the point cannot be flattened to it within the subdivision limit returns false, so
   * pick one in proportion to the path's size.
   *
   * @param point Point to test.
   * @param fillRule Fill rule to use (NonZero or EvenOdd).
   * @param boundaryTolerance Distance from the boundary that still counts as inside. Must be
   *   finite and non-negative; otherwise the result is false.
   */
  bool isInside(const Vector2d& point, FillRule fillRule, double boundaryTolerance) const;

  /**
   * Returns true if the given point is within \p maximumDistance of any path segment.
   *
   * This is a distance to the path, not a stroke width: a stroke reaches only half its width to
   * each side. Returns false if the query exceeds its work or subdivision limits.
   *
   * @param point Point to test.
   * @param maximumDistance Maximum distance from the path that counts as a hit.
   */
  bool isOnPath(const Vector2d& point, double maximumDistance) const;

  /// Result of sampling the path at a given arc length distance.
  struct PointOnPath {
    Vector2d point;     ///< Position on the path.
    Vector2d tangent;   ///< Un-normalized tangent vector. Measured paths use the limiting direction
                        ///< at a curve endpoint whose derivative is zero.
    double angle;       ///< Tangent angle in radians (atan2).
    bool valid = true;  ///< False if the distance is negative, non-finite, or exceeds the path
                        ///< length, or if the path has no drawable segments or could not be
                        ///< measured.
  };

  /**
   * Precomputed arc-length index for repeated path sampling.
   *
   * Construction is linear in the number of path commands. Sampling uses a
   * binary search over drawable segments, so text-on-path does not rescan the
   * complete source path once per glyph.
   */
  class MeasuredPath {
  public:
    /// Side of a connected segment boundary used for its tangent and normal.
    enum class BoundarySide : uint8_t {
      Incoming,  ///< Sample the segment ending at the boundary.
      Outgoing,  ///< Sample the connected segment beginning at the boundary.
    };

    /// Return the total measured arc length, or infinity when the measurement is not valid.
    [[nodiscard]] double pathLength() const { return totalLength_; }

    /// Sample this measured path at the given arc length.
    [[nodiscard]] PointOnPath pointAtArcLength(
        double distance, BoundarySide boundarySide = BoundarySide::Incoming) const;

    /// Return an owning list of cumulative distances at the drawable segment endpoints.
    [[nodiscard]] std::vector<double> segmentEndDistances() const;

    /// Number of drawable segments retained by this index.
    [[nodiscard]] std::size_t segmentCount() const { return segments_.size(); }

    /// Return true when measurement completed within its numeric and work limits.
    [[nodiscard]] bool valid() const { return valid_; }

    /// Number of command visits and recursive subdivisions used to build this index.
    [[nodiscard]] std::size_t measurementWorkUnits() const { return measurementWorkUnits_; }

    /// Exact object and vector-capacity bytes retained by this index, or nullopt on overflow.
    [[nodiscard]] std::optional<std::size_t> retainedBytes() const;

  private:
    friend class Path;

    std::optional<std::size_t> segmentIndexAtArcLength(double& distance,
                                                       BoundarySide boundarySide) const;
    std::optional<std::size_t> outgoingSegmentIndexAtBoundary(std::size_t incomingIndex,
                                                              double& distance) const;

    enum class SegmentType : uint8_t { Line, Cubic };

    struct ArcSample {
      double t = 0.0;
      double length = 0.0;
    };

    struct Segment {
      SegmentType type = SegmentType::Line;
      std::array<Vector2d, 4> points{};
      double startLength = 0.0;
      double endLength = 0.0;
      std::size_t firstSample = 0;
      std::size_t sampleCount = 0;
      bool connectedToPrevious = false;
    };

    std::vector<Segment> segments_;
    std::vector<ArcSample> arcSamples_;
    Vector2d endpoint_;
    double totalLength_ = 0.0;
    std::size_t measurementWorkUnits_ = 0;
    bool valid_ = true;
  };

  /// Build a reusable arc-length index for this path.
  [[nodiscard]] MeasuredPath measure() const;

  /**
   * Builds an arc-length index without consuming more than @p maximumWorkUnits command visits
   * and recursive subdivisions.
   *
   * Values above @ref kMaximumGeometryQueryWork are clamped to that existing per-query ceiling.
   * If the supplied allowance is exhausted, the returned measurement is invalid and reports the
   * work it consumed.
   *
   * @param maximumWorkUnits Caller-provided work allowance for this query.
   */
  [[nodiscard]] MeasuredPath measure(std::size_t maximumWorkUnits) const;

  /**
   * Bytes needed to reserve the maximum possible segment array before measurement starts.
   *
   * Callers retaining a MeasuredPath can preflight this base allocation before calling measure().
   * Returns nullopt if the path has more than \ref kMaximumGeometryQueryWork commands, or if the
   * estimate overflows or exceeds the per-index retained-memory cap.
   */
  [[nodiscard]] std::optional<std::size_t> measurementBaseRetainedBytes() const;

  /**
   * Conservative retained-byte ceiling for a measurement with the given work allowance.
   * Includes segment and adaptive arc-sample vector capacity.
   */
  [[nodiscard]] std::optional<std::size_t> measurementRetainedBytesUpperBound(
      std::size_t maximumWorkUnits) const;

  /// Largest measurement work allowance whose conservative retention fits in p maximumBytes.
  [[nodiscard]] std::size_t measurementWorkLimitForRetainedBytes(std::size_t maximumBytes) const;

  /// Compute the total arc length of the path.
  ///
  /// Line segments are measured directly. Quadratic Bezier curves are elevated to cubics.
  /// Cubic Bezier arc lengths are approximated via recursive subdivision. Returns infinity when
  /// the path cannot be measured within its numeric, work, and memory limits.
  double pathLength() const;

  /// Sample the path at the given arc length \p distance from the start.
  ///
  /// Returns the position, tangent vector, and tangent angle at that distance. If \p distance
  /// exceeds the total path length, returns the endpoint with \c valid = false. A negative or
  /// non-finite \p distance, or a path that cannot be measured, also returns \c valid = false.
  PointOnPath pointAtArcLength(double distance) const;

  /**
   * Find the command that draws the path at a distance along it.
   *
   * This is the first command whose end is at least \p distance along the path, so a distance on
   * the boundary of two commands gives the earlier one, and zero gives the leading \c Verb::MoveTo.
   *
   * @param distance Distance along the path, clamped to `[0, pathLength()]`.
   * @return Index into \ref commands, or \c std::nullopt if the path is empty or cannot be
   *   measured, or \p distance is NaN or infinite.
   */
  std::optional<std::size_t> commandIndexAtArcLength(double distance) const;

  /**
   * Evaluate the position on segment \p index at parameter \p t in [0, 1].
   *
   * - MoveTo: returns the point.
   * - LineTo / ClosePath: linear interpolation.
   * - QuadTo: De Casteljau quadratic evaluation.
   * - CurveTo: De Casteljau cubic evaluation.
   *
   * @param index Command index.
   * @param t Parameter in [0, 1].
   */
  Vector2d pointAt(size_t index, double t) const;

  /**
   * Return the un-normalized tangent vector at segment \p index, parameter \p t.
   *
   * The tangent is the first derivative of the curve at \p t. For degenerate cubic curves where
   * the derivative is zero, the parameter is slightly adjusted and retried.
   *
   * - MoveTo: forwards to the next segment's tangent at t=0.
   * - LineTo / ClosePath: constant direction (endpoint - startPoint).
   * - QuadTo: derivative of the quadratic Bézier.
   * - CurveTo: derivative of the cubic Bézier.
   *
   * @param index Command index.
   * @param t Parameter in [0, 1].
   */
  Vector2d tangentAt(size_t index, double t) const;

  /**
   * Return the normal vector (perpendicular to the tangent) at segment \p index, parameter \p t.
   *
   * Computed as the 90-degree counter-clockwise rotation of \ref tangentAt, so it is not normalized
   * and has the same length as the tangent.
   *
   * @param index Command index.
   * @param t Parameter in [0, 1].
   */
  Vector2d normalAt(size_t index, double t) const;

  /**
   * Compute a bounding box of the path's on-curve points, extended to include miter tips.
   *
   * The box is not expanded by half the stroke width, and curve control points and extrema are
   * not included. At each join between segments, a miter tip is placed at a distance of
   * `strokeWidth / sin(theta / 2)` from the join vertex, where theta is the angle between the two
   * segments. The tip is included only when that distance is less than \p miterLimit and the join
   * is not straight.
   *
   * @pre The path is not empty.
   * @param strokeWidth Width of the stroke.
   * @param miterLimit Maximum miter length, compared directly against the tip distance above.
   * @return Bounding box of the on-curve points and the included miter tips.
   */
  Box2d strokeMiterBounds(double strokeWidth, double miterLimit) const;

  /// @}

  /// @name Conversions
  /// @{

  /**
   * Convert all cubic Bézier curves to quadratic approximations within \p tolerance.
   *
   * This is critical for the Slug GPU rendering pipeline, where quadratic root-finding in the
   * fragment shader is significantly cheaper than cubic.
   *
   * @param tolerance Maximum allowed distance between the cubic and its quadratic approximation.
   *                  Default 0.1 is suitable for text-size content.
   * @return A new Path containing only MoveTo, LineTo, QuadTo, and ClosePath verbs.
   */
  Path cubicToQuadratic(double tolerance = 0.1) const;

  /// Axis along which \ref toMonotonic splits curves.
  enum class MonotonicAxis : uint8_t {
    Y,  ///< Split at Y-extrema (each segment monotonic in Y) - horizontal-ray banding.
    X,  ///< Split at X-extrema (each segment monotonic in X) - vertical-ray banding.
  };

  /**
   * Split all curves at the chosen axis's extrema so each segment is monotonic along it.
   *
   * Required for Slug band decomposition - a Y-monotonic curve intersects any horizontal
   * band boundary at most once (horizontal ray); an X-monotonic curve intersects any
   * vertical band boundary at most once (vertical ray, used by Slug dual-ray coverage).
   *
   * @param axis The axis to make monotonic along (default Y for the horizontal-ray path).
   * @return A new Path where every QuadTo and CurveTo segment is monotonic along @p axis.
   */
  Path toMonotonic(MonotonicAxis axis = MonotonicAxis::Y) const;

  /**
   * Flatten all curves to line segments within \p tolerance.
   *
   * Each curve is subdivided at most \ref kMaximumFlattenSubdivisionDepth levels deep, so an
   * extreme curve may deviate from its approximation by more than \p tolerance.
   *
   * @param tolerance Maximum distance between the curve and its line approximation.
   * @return A new Path containing only MoveTo, LineTo, and ClosePath verbs, or an empty Path when
   *   \p tolerance is not a positive finite number.
   */
  Path flatten(double tolerance = 0.25) const;

  /**
   * Reverse the direction of travel, tracing the same geometry from end to start.
   *
   * Subpaths are emitted in reverse order and each is traced backwards, so a distance measured
   * from the start of the result covers the same points as the same distance measured back from
   * the end of the original. A closed subpath stays closed.
   *
   * The result carries no arc-decomposition grouping: an arc that was expanded into several
   * cubics reverses into ordinary cubics, so marker placement must use the original path. Repeated
   * closepaths are left out for the same reason.
   *
   * @return A new Path tracing this path's geometry in the opposite direction.
   */
  Path reversed() const;

  /**
   * Convert this path's stroke to a filled outline.
   *
   * Takes stroke parameters and returns a new closed Path whose fill region represents the area
   * that would be covered by stroking this path with the given style.
   *
   * The implementation flattens curves to line segments first, then offsets each segment by
   * `width/2` perpendicular to the segment direction, applying the specified line join at corners
   * and line cap at open subpath endpoints.
   *
   * The tolerance is deliberately NOT defaulted. It is expressed in this path's
   * own coordinate space, so the correct value depends on the scale at which
   * the result is consumed: rendering callers must derive it from their device
   * transform (`donner::geode::StrokeFlattenToleranceFor`), while callers that
   * stay in path-local space (hit testing, bounds) pass
   * \ref kLocalFlattenTolerance. Requiring an explicit argument makes that
   * choice a compile-time obligation for every call site, so a scale-blind
   * stroke cannot be reintroduced by accident.
   *
   * The result is a union of overlapping, positive-winding pieces and must
   * be consumed with \ref FillRule::NonZero.
   *
   * @param style Stroke parameters (width, cap, join, miter limit, dash pattern).
   * @param flattenTolerance Tolerance for approximating curves, round caps, round joins and
   *   zero-length round dots with line segments, in this path's coordinate space. Curves smaller
   *   than half the stroke width use a proportionally smaller tolerance.
   * @param usedCoarserOutline If not null, set to whether the outline with the smaller tolerance
   * was refused for its size and the result is a second one without it. A caller that limits its
   * work has to count both.
   * @param outlineRefused If not null, set to whether the returned path is empty because a point
   * or dash work budget was exhausted or intermediate geometry overflowed, as opposed to
   * legitimately producing no stroke area (empty path, non-positive or non-finite width or
   * tolerance, zero-length stroke with no caps, or a path inside a dash gap).
   *
   * @return A new Path representing the filled outline of the stroke. Returns an empty Path when
   *   this path is empty, when the stroke width or \p flattenTolerance is not a positive finite
   *   number, when the stroke has no area, or when the outline cannot be represented: the aggregate
   *   point budget or the dash work budget is exhausted, or a piece's coordinates or corner
   *   products do not fit a double.
   */
  Path strokeToFill(const StrokeStyle& style, double flattenTolerance,
                    bool* usedCoarserOutline = nullptr, bool* outlineRefused = nullptr) const;

  /// @}

  /// @name Serialization
  /// @{

  /**
   * Serialize this path to its canonical SVG `d` attribute text.
   *
   * Commands are emitted using absolute uppercase letters with a single space
   * between parameters.  Integers are emitted without a decimal point; fractional
   * values use the shortest round-trippable decimal form (C++20 `{}` format).
   *
   * Supported verbs and output format:
   * - MoveTo    → `M x y`, or nothing for one that the builder added after a closepath
   * - LineTo    → `L x y`
   * - QuadTo    → `Q cx cy x y`
   * - CurveTo   → `C c1x c1y c2x c2y x y`
   * - ClosePath → `Z`, once more for each repeated closepath
   *
   * Arc commands (`PathBuilder::arcTo`) are decomposed to cubic Bézier curves
   * by the builder before they reach the Path data model, so they appear as
   * one or more `C` segments here.
   *
   * Round-trips with `donner::svg::parser::PathParser::Parse`.
   *
   * @return SVG path `d` string, empty string for an empty path.
   */
  RcString toSVGPathData() const;

  /// @}

  /// @name Iteration
  /// @{

  /**
   * Iterate over path segments, calling \p fn for each command.
   *
   * The callback receives the verb and a span of the points consumed by that verb:
   * - MoveTo: 1 point (destination)
   * - LineTo: 1 point (destination)
   * - QuadTo: 2 points (control, end)
   * - CurveTo: 3 points (c1, c2, end)
   * - ClosePath: 0 points
   *
   * @param fn Callback invoked for each command.
   */
  template <typename F>
  void forEach(F&& fn) const {
    for (const auto& cmd : commands_) {
      const size_t n = pointsPerVerb(cmd.verb);
      fn(cmd.verb, std::span<const Vector2d>(points_.data() + cmd.pointIndex, n));
    }
  }

  /// Vertex in a path's edge list, used for marker placement.
  struct Vertex {
    Vector2d point;        ///< Point on the path.
    Vector2d orientation;  ///< Orientation of the path at the point, normalized.

    /// Ostream operator for Vertex, which outputs a human-readable representation.
    friend std::ostream& operator<<(std::ostream& os, const Vertex& vertex) {
      return os << "Vertex(point=" << vertex.point << ", orientation=" << vertex.orientation << ")";
    }
  };

  /// Returns the vertices of the path as a flat list for marker placement.
  ///
  /// Each vertex contains a point on the path and an orientation vector indicating the direction
  /// at that point. For vertices at joints between segments, the orientation is interpolated
  /// between the outgoing tangent of the previous segment and the incoming tangent of the next.
  /// Each repeated closepath adds a vertex at the start of the subpath it repeats.
  std::vector<Vertex> vertices() const;

  /// @}

  /// Returns the number of points consumed by a given verb.
  static constexpr size_t pointsPerVerb(Verb verb) {
    switch (verb) {
      case Verb::MoveTo: return 1;
      case Verb::LineTo: return 1;
      case Verb::QuadTo: return 2;
      case Verb::CurveTo: return 3;
      case Verb::ClosePath: return 0;
    }
    return 0;
  }

  /// Ostream output operator.
  friend std::ostream& operator<<(std::ostream& os, const Path& path);

  /// Value equality. Two paths compare equal iff their command verb /
  /// point-index sequences match and their points compare equal with
  /// `Vector2d::operator==`, which allows an absolute difference of machine
  /// epsilon per coordinate. `Command::isInternal` and `Command::repeatedCloses`
  /// are compared too, because they change the vertices. Used to skip redundant
  /// updates when shape attributes recompute to the same geometry.
  bool operator==(const Path& other) const {
    return points_ == other.points_ &&
           std::ranges::equal(commands_, other.commands_, [](const Command& a, const Command& b) {
             return a == b && a.isInternal == b.isInternal && a.repeatedCloses == b.repeatedCloses;
           });
  }

private:
  friend class PathBuilder;

  /// Append the flattened path to \p builder. A stroke outline passes its \p strokeHalfWidth, which
  /// reduces the tolerance for curves smaller than that; other callers pass zero. If
  /// \p endsInsideCurve is not null, it gets an entry for each appended LineTo: whether that line
  /// ends inside a curve, not at the end of a command. Returns false when the builder's point
  /// budget is exhausted.
  [[nodiscard]] bool flattenInto(PathBuilder& builder, double tolerance, double strokeHalfWidth,
                                 std::vector<bool>* endsInsideCurve) const;

  /// Whether the path has a curve whose control polygon is shorter than \p length.
  bool hasCurveShorterThan(double length) const;

  /// Outline the stroke of the path flattened with \ref flattenInto, which gets \p curveHalfWidth
  /// as its half width. Sets \p refused when a point or dash work budget is exhausted or
  /// intermediate geometry overflows.
  Path strokeFlattened(const StrokeStyle& style, double flattenTolerance, double curveHalfWidth,
                       bool& refused) const;

  std::vector<Vector2d> points_;
  std::vector<Command> commands_;
};

/**
 * Mutable builder for constructing immutable \ref Path objects.
 *
 * Usage:
 * ```
 * Path path = PathBuilder()
 *     .moveTo({0, 0})
 *     .lineTo({100, 0})
 *     .quadTo({100, 100}, {0, 100})
 *     .closePath()
 *     .build();
 * ```
 */
class PathBuilder {
public:
  /// Create a builder with no point limit.
  PathBuilder() = default;

  /**
   * Create a builder that holds at most \p maximumPoints points.
   *
   * A command that would exceed the limit is rejected, along with every later command, and
   * \ref exceededMaximumPoints reports true.
   *
   * @param maximumPoints Maximum number of points the built path may hold.
   */
  explicit PathBuilder(std::size_t maximumPoints) : maximumPoints_(maximumPoints) {}

  /// @name Path construction
  /// @{

  /// Start a new subpath at \p point.
  PathBuilder& moveTo(const Vector2d& point);

  /// Line from the current point to \p point.
  PathBuilder& lineTo(const Vector2d& point);

  /// Quadratic Bézier from the current point through \p control to \p end.
  PathBuilder& quadTo(const Vector2d& control, const Vector2d& end);

  /// Cubic Bézier from the current point through \p c1, \p c2 to \p end.
  PathBuilder& curveTo(const Vector2d& c1, const Vector2d& c2, const Vector2d& end);

  /**
   * Elliptical arc from the current point to \p end. Directly after \ref closePath, the arc starts
   * at the last moveTo point.
   *
   * The arc is decomposed into cubic Bézier curves internally.
   *
   * Out-of-range parameters are handled as in the SVG arc implementation notes: an arc whose end
   * point equals the current point is omitted, a zero radius produces a straight line to \p end,
   * negative radii use their absolute values, and radii too small to reach \p end are scaled up.
   *
   * @param radius Ellipse radius (before rotation).
   * @param rotationRadians X-axis rotation of the ellipse in radians.
   * @param largeArc True for arc length >= 180 degrees.
   * @param sweep True for positive-angle arc direction.
   * @param end End point of the arc.
   */
  PathBuilder& arcTo(const Vector2d& radius, double rotationRadians, bool largeArc, bool sweep,
                     const Vector2d& end);

  /// Close the current subpath with a straight line back to the last moveTo point. Directly after
  /// another closePath, adds no command and only counts up \ref Path::Command::repeatedCloses. Has
  /// no effect on an empty path.
  PathBuilder& closePath();

  /// @}

  /// @name Shape helpers
  /// @{

  /// Add an axis-aligned rectangle.
  PathBuilder& addRect(const Box2d& rect);

  /// Add a rounded rectangle with corner radii \p rx and \p ry. The radii are clamped to half the
  /// width and height of \p rect; if either is not positive, a plain rectangle is added.
  PathBuilder& addRoundedRect(const Box2d& rect, double rx, double ry);

  /// Add an ellipse inscribed in \p bounds.
  PathBuilder& addEllipse(const Box2d& bounds);

  /// Add a circle with center \p center and radius \p radius.
  PathBuilder& addCircle(const Vector2d& center, double radius);

  /// Append all commands from \p path.
  PathBuilder& addPath(const Path& path);

  /// @}

  /// @name State
  /// @{

  /// Returns the last point appended to the path, or (0,0) if empty. \ref closePath appends no
  /// point, so after it this is still the point before the close, not the subpath start.
  Vector2d currentPoint() const;

  /// Returns true if no commands have been added.
  bool empty() const { return path_.commands_.empty(); }

  /// Returns true if a command was rejected because the configured point limit was reached, or
  /// after \ref rejectRemainingCommands.
  bool exceededMaximumPoints() const { return exceededMaximumPoints_; }

  /// Refuse every further command, reported through \ref exceededMaximumPoints. A caller uses
  /// this when it cannot represent its geometry, so the caller can fail closed instead of
  /// building a partial path. \ref build still returns the commands accepted before the
  /// rejection and clears the flag, so a caller that needs a fail-closed result checks
  /// \ref exceededMaximumPoints first and discards the partial path.
  void rejectRemainingCommands() { exceededMaximumPoints_ = true; }

  /// @}

  /// Build the immutable Path. The builder is reset after this call.
  Path build();

private:
  void ensureMoveTo();
  bool canAppendPoints(std::size_t count);

  Path path_;
  Vector2d lastMoveTo_;
  uint32_t moveToPointIndex_ = 0;
  bool hasMoveTo_ = false;
  std::size_t maximumPoints_ = std::numeric_limits<std::size_t>::max();
  bool exceededMaximumPoints_ = false;
};

}  // namespace donner
