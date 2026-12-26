#include "donner/svg/components/shape/StrokeGeometry.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <optional>
#include <span>

#include "donner/base/MathUtils.h"
#include "donner/base/PathOps.h"
#include "donner/svg/components/PathLengthComponent.h"
#include "donner/svg/components/layout/LayoutSystem.h"
#include "donner/svg/components/layout/TransformComponent.h"

namespace donner::svg::components {

namespace {

/// Fraction of the geometry's size that counts as on its outline.
constexpr double kRelativeBoundaryTolerance = 1e-5;

/// Fraction of the stroke width that a flattened stroke outline may deviate from the exact one.
constexpr double kStrokeWidthFlattenFraction = 1e-3;

/// Fraction of the geometry's size that bounds the flattening tolerance from below, so a hairline
/// on a large path does not exceed the stroke outline's point budget.
constexpr double kRelativeFlattenFloor = 1e-6;

/// Returns true if \p dashArray has a dash, as opposed to a gap, that is not zero. An odd number of
/// values is repeated once, so each value is a dash then.
bool HasVisibleDash(const std::vector<double>& dashArray) {
  const std::size_t step = dashArray.size() % 2 == 0 ? 2 : 1;
  for (std::size_t i = 0; i < dashArray.size(); i += step) {
    if (dashArray[i] > 0.0) {
      return true;
    }
  }
  return false;
}

/// Scales the dashes and the offset of \p lengths, except percentages, from the author path length
/// \p authorLength to the path's \p actualLength. If the author path length is zero, every scaled
/// distance except zero becomes infinite.
void ApplyAuthorPathLength(ShapeStrokeLengths& lengths, const StrokeDasharray& dashArray,
                           bool offsetIsPercent, double authorLength, double actualLength) {
  const double scale =
      authorLength > 0.0 ? actualLength / authorLength : std::numeric_limits<double>::infinity();
  const auto scaled = [scale](double distance) { return distance == 0.0 ? 0.0 : distance * scale; };
  if (!offsetIsPercent) {
    lengths.dashOffset = scaled(lengths.dashOffset);
  }
  for (std::size_t i = 0; i < dashArray.size(); ++i) {
    if (!dashArray[i].usesPercentage()) {
      lengths.dashArray[i] = scaled(lengths.dashArray[i]);
    }
  }
}

/// Returns true if a dash, a gap or the offset of \p lengths is not finite.
bool HasInfiniteDash(const ShapeStrokeLengths& lengths) {
  return !std::isfinite(lengths.dashOffset) ||
         std::ranges::any_of(lengths.dashArray,
                             [](double distance) { return !std::isfinite(distance); });
}

/// Replaces infinite distances in the dashes and the offset of \p lengths with finite ones that
/// draw the same stroke.
///
/// \param lengths Lengths in the space the stroke is drawn in.
/// \param pathLength Upper bound for the length of the path in that space.
void ReplaceInfiniteDashes(ShapeStrokeLengths& lengths, double pathLength) {
  if (!std::isfinite(lengths.dashOffset)) {
    // SVG 2 does not define where an infinite offset starts in the pattern. Draw a solid stroke, as
    // browsers do, unless the pattern has only gaps.
    lengths.dashOffset = 0.0;
    if (HasVisibleDash(lengths.dashArray)) {
      lengths.dashArray.clear();
      return;
    }
  }

  // The offset is finite. If it starts in an infinite first dash, the stroke has no gap, so it is
  // solid: a dash would leave a closed path without the join at its start.
  const bool startsInInfiniteDash =
      lengths.dashOffset >= 0.0 && !std::isfinite(lengths.dashArray.front());
  // Otherwise the stroke ends before or in the first infinite dash or gap. This distance reaches
  // past the end of the path from any point in the finite part of the pattern.
  const double beyondPath = pathLength * 2.0 + std::abs(lengths.dashOffset) + 1.0;
  if (startsInInfiniteDash || !std::isfinite(beyondPath)) {
    lengths.dashArray.clear();
    return;
  }
  for (double& dashLength : lengths.dashArray) {
    dashLength = std::fmin(dashLength, beyondPath);
  }
}

/// Upper bound for the length of a path of length \p localLength in the space its stroke is drawn
/// in.
double StrokedPathLengthBound(double localLength, NonScalingStrokeMode mode,
                              const Transform2d& worldFromEntity) {
  if (mode != NonScalingStrokeMode::HostSpace) {
    return localLength;
  }
  const auto& m = worldFromEntity.data;
  return localLength * std::hypot(std::hypot(m[0], m[1]), std::hypot(m[2], m[3]));
}

LineCap ToLineCap(StrokeLinecap cap) {
  switch (cap) {
    case StrokeLinecap::Butt: return LineCap::Butt;
    case StrokeLinecap::Round: return LineCap::Round;
    case StrokeLinecap::Square: return LineCap::Square;
  }
  return LineCap::Butt;
}

LineJoin ToLineJoin(StrokeLinejoin join) {
  switch (join) {
    case StrokeLinejoin::Miter: return LineJoin::Miter;
    case StrokeLinejoin::Round: return LineJoin::Round;
    case StrokeLinejoin::Bevel: return LineJoin::Bevel;
  }
  return LineJoin::Miter;
}

/// Largest extent of \p box, or zero when it is empty or not finite.
double Extent(const Box2d& box) {
  const double extent = std::max(box.width(), box.height());
  return std::isfinite(extent) ? extent : 0.0;
}

/// Collects the segments near a point of one subpath at a time and appends them to a path. Segments
/// that are not near are only counted, so they need no memory.
class NearSegmentCollector {
public:
  NearSegmentCollector(const Vector2d& point, double distance)
      : point_(point), distance_(distance) {}

  void add(const Path::Command& command, std::span<const Vector2d> points) {
    switch (command.verb) {
      case Path::Verb::MoveTo:
        finishSubpath(/*closed=*/false);
        start_ = points[command.pointIndex];
        current_ = start_;
        hasMoveTo_ = true;
        break;
      case Path::Verb::LineTo:
        addSegment(command.verb, points.subspan(command.pointIndex, 1));
        break;
      case Path::Verb::QuadTo:
        addSegment(command.verb, points.subspan(command.pointIndex, 2));
        break;
      case Path::Verb::CurveTo:
        addSegment(command.verb, points.subspan(command.pointIndex, 3));
        break;
      case Path::Verb::ClosePath:
        finishSubpath(/*closed=*/true);
        current_ = start_;
        hasMoveTo_ = false;
        break;
    }
  }

  Path build() {
    finishSubpath(/*closed=*/false);
    return builder_.build();
  }

private:
  struct Segment {
    std::size_t index;  ///< Position in the subpath, also counting the segments that are not near.
    Path::Verb verb;
    Vector2d start;
    std::array<Vector2d, 3> points;
  };

  void addSegment(Path::Verb verb, std::span<const Vector2d> points) {
    Box2d hull = Box2d::CreateEmpty(current_);
    for (const Vector2d& point : points) {
      hull.addPoint(point);
    }
    if (hull.inflatedBy(distance_).contains(point_)) {
      Segment& segment = nearSegments_.emplace_back(
          Segment{.index = segmentCount_, .verb = verb, .start = current_, .points = {}});
      std::ranges::copy(points, segment.points.begin());
    }
    ++segmentCount_;
    current_ = points.back();
  }

  void append(const Segment& segment) {
    switch (segment.verb) {
      case Path::Verb::QuadTo: builder_.quadTo(segment.points[0], segment.points[1]); break;
      case Path::Verb::CurveTo:
        builder_.curveTo(segment.points[0], segment.points[1], segment.points[2]);
        break;
      default: builder_.lineTo(segment.points[0]); break;
    }
  }

  void finishSubpath(bool closed) {
    if (closed && segmentCount_ == 0 && hasMoveTo_) {
      addLineToStart();
      closed = false;
    }
    if (nearSegments_.size() == segmentCount_) {
      appendSubpath(closed);
    } else {
      appendNearRuns(closed);
    }
    nearSegments_.clear();
    segmentCount_ = 0;
  }

  void addLineToStart() { addSegment(Path::Verb::LineTo, std::span(&start_, 1)); }

  void appendSubpath(bool closed) {
    if (nearSegments_.empty()) {
      return;
    }
    builder_.moveTo(nearSegments_.front().start);
    for (const Segment& segment : nearSegments_) {
      append(segment);
    }
    if (closed) {
      builder_.closePath();
    }
  }

  void appendNearRuns(bool closed) {
    std::size_t first = 0;
    if (closed) {
      if (current_ != start_) {
        addLineToStart();
      }
      // Begin after a segment that is left out, so that the join at the subpath's start is kept.
      while (first < nearSegments_.size() && nearSegments_[first].index == first) {
        ++first;
      }
    }
    std::optional<std::size_t> connectedIndex;
    for (std::size_t i = 0; i < nearSegments_.size(); ++i) {
      const Segment& segment = nearSegments_[(first + i) % nearSegments_.size()];
      if (segment.index != connectedIndex) {
        builder_.moveTo(segment.start);
      }
      append(segment);
      connectedIndex = (segment.index + 1) % segmentCount_;
    }
  }

  Vector2d point_;
  double distance_;
  Vector2d start_;
  Vector2d current_;
  bool hasMoveTo_ = false;
  std::vector<Segment> nearSegments_;
  std::size_t segmentCount_ = 0;
  PathBuilder builder_;
};

bool IsFinite(const Vector2d& point) {
  return std::isfinite(point.x) && std::isfinite(point.y);
}

/// Resolves `stroke-dasharray` and `stroke-dashoffset` into \p lengths, including the author path
/// length, which can make them infinite.
void ResolveDashes(ShapeStrokeLengths& lengths, const StrokeDasharray& dashArray,
                   EntityHandle dataHandle, EntityHandle styleHandle,
                   const PropertyRegistry& properties, const ComputedPathComponent* computedPath,
                   StrokeLengthResolver& toPixels) {
  const Lengthd dashOffset = properties.strokeDashoffset.get().value();
  lengths.dashOffset = toPixels(dashOffset);
  lengths.dashArray.reserve(dashArray.size());
  for (const Lengthd& dashLength : dashArray) {
    lengths.dashArray.push_back(toPixels(dashLength));
  }

  const std::optional<double> authorLength =
      ResolveAuthorPathLength(dataHandle, styleHandle, properties);
  if (!authorLength || !computedPath) {
    return;
  }
  const double actualLength = computedPath->localPathLength();
  if (actualLength > 0.0 && std::isfinite(actualLength)) {
    ApplyAuthorPathLength(lengths, dashArray, dashOffset.usesPercentage(), *authorLength,
                          actualLength);
  }
}

}  // namespace

std::optional<double> ResolveAuthorPathLength(EntityHandle dataHandle, EntityHandle styleHandle,
                                              const PropertyRegistry& properties) {
  if (!properties.pathLength.isSpecified()) {
    return AuthoredPathLength(*dataHandle.registry(), dataHandle.entity());
  }
  const std::optional<Lengthd> length = properties.pathLength.get();
  if (!length) {
    return std::nullopt;
  }
  StrokeLengthResolver toPixels(styleHandle, LayoutSystem().getViewBox(dataHandle));
  return std::max(0.0, toPixels(*length));
}

double StrokeLengthResolver::operator()(const Lengthd& length) {
  if (length.isAbsoluteSize() || length.unit == Lengthd::Unit::Percent) {
    return length.toPixels(viewBox_, FontMetrics{}, Lengthd::Extent::Mixed) * scale_;
  }
  // Most strokes have only unitless or absolute lengths. Fetch the full font and viewport
  // context once when a width or dash actually needs it.
  if (!metrics_) {
    metrics_ = LayoutSystem::resolveFontMetrics(*style_.registry(), style_.entity(), viewBox_);
  }
  return length.toPixels(viewBox_, *metrics_, Lengthd::Extent::Mixed) * scale_;
}

ShapeStrokeLengths ResolveShapeStrokeLengths(EntityHandle dataHandle, EntityHandle styleHandle,
                                             const PropertyRegistry& properties,
                                             const ComputedPathComponent* computedPath,
                                             NonScalingStrokeMode mode,
                                             const Transform2d& worldFromEntity) {
  const Box2d viewBox = LayoutSystem().getViewBox(styleHandle);
  StrokeLengthResolver toPixels(styleHandle, viewBox);

  ShapeStrokeLengths lengths;
  lengths.width = toPixels(properties.strokeWidth.get().value());

  const std::optional<StrokeDasharray> dashArray = properties.strokeDasharray.get();
  if (!dashArray || dashArray->empty()) {
    lengths.dashOffset = toPixels(properties.strokeDashoffset.get().value());
  } else {
    ResolveDashes(lengths, *dashArray, dataHandle, styleHandle, properties, computedPath, toPixels);
  }

  // `vector-effect: non-scaling-stroke` keeps the stroke geometry constant in host (root canvas)
  // space. A `HostSpace` stroke reaches that exactly by stroking the centerline after the element
  // CTM has been applied, so it keeps the authored width here.
  //
  // A `ScaledLocal` stroke strokes local geometry, so the local width and dash pattern are
  // pre-divided by sqrt(|det(CTM)|) to land at the authored width once the CTM is applied. That
  // scalar is exact under a similarity CTM; text and pattern strokes are stroked in local space
  // under any CTM, so under an anisotropic one their drawn width is the geometric mean of the two
  // axis widths.
  const double effectiveWidth = EffectiveStrokeWidth(lengths.width, mode, worldFromEntity);
  if (lengths.width > 0.0 && effectiveWidth != lengths.width) {
    const double widthScale = effectiveWidth / lengths.width;
    lengths.width = effectiveWidth;
    lengths.dashOffset *= widthScale;
    for (double& dashLength : lengths.dashArray) {
      dashLength *= widthScale;
    }
  }

  if (computedPath && !lengths.dashArray.empty() && HasInfiniteDash(lengths)) {
    ReplaceInfiniteDashes(
        lengths, StrokedPathLengthBound(computedPath->localPathLength(), mode, worldFromEntity));
  }
  return lengths;
}

double FillBoundaryTolerance(const Box2d& pathBounds) {
  return kRelativeBoundaryTolerance * Extent(pathBounds);
}

bool IsPointInFillArea(const Path& path, FillRule fillRule, const Vector2d& point) {
  if (!IsFinite(point) || path.empty()) {
    return false;
  }
  return path.isInside(point, fillRule, FillBoundaryTolerance(path.bounds()));
}

bool HasFillAtPoint(const Path& path, FillRule fillRule, const Vector2d& point) {
  if (!IsPointInFillArea(path, fillRule, point)) {
    return false;
  }
  const double tolerance = FillBoundaryTolerance(path.bounds());
  if (!path.isOnPath(point, tolerance)) {
    return true;
  }
  if (!(tolerance > 0.0)) {
    return false;  // All points of the path are the same.
  }

  // The point is on an edge, which can belong to a line without area. Look for area in a small
  // square around the point, scaled up to a size for which the search is made.
  const double searchDistance = 2.0 * tolerance;
  const double scale = 1.0 / searchDistance;
  if (!std::isfinite(scale)) {
    return false;
  }
  const Transform2d squareFromPath = Transform2d::Translate(-point) * Transform2d::Scale(scale);
  const Box2d square({-1, -1}, {1, 1});
  if (SampledEdgeHasFill(path, fillRule, squareFromPath, square, RectSide::Inside)) {
    return true;
  }
  const FilledArea area = FindFilledArea(path, fillRule, squareFromPath, square);
  return area.tooComplex || area.bounds.has_value();
}

Transform2d HostFromEntityTransform(EntityHandle entity) {
  // Copy out of the component before computing the root transform, which can emplace components.
  const ComputedAbsoluteTransformComponent& absolute =
      LayoutSystem().getAbsoluteTransformComponent(entity);
  const bool worldIsCanvas = absolute.worldIsCanvas;
  const Transform2d worldFromEntity = absolute.worldFromEntity;
  if (!worldIsCanvas) {
    return worldFromEntity;
  }
  return worldFromEntity * LayoutSystem().getCanvasFromDocumentTransform(*entity.registry());
}

StrokeStyle SolidStrokeStyle(const PropertyRegistry& properties, double width) {
  return StrokeStyle{.width = width,
                     .cap = ToLineCap(properties.strokeLinecap.get().value()),
                     .join = ToLineJoin(properties.strokeLinejoin.get().value()),
                     .miterLimit = properties.strokeMiterlimit.get().value()};
}

Path PathPartNearPoint(const Path& path, const Vector2d& point, double distance) {
  NearSegmentCollector collector(point, distance);
  for (const Path::Command& command : path.commands()) {
    collector.add(command, path.points());
  }
  return collector.build();
}

double StrokeHitFlattenTolerance(const Box2d& bounds, double width) {
  return std::max(kStrokeWidthFlattenFraction * width,
                  kRelativeFlattenFloor * (Extent(bounds) + width));
}

bool IsPointInStrokeOutline(EntityHandle dataHandle, const PropertyRegistry& properties,
                            const ComputedPathComponent& computedPath,
                            const Transform2d& worldFromEntity, const Vector2d& point) {
  if (!IsFinite(point) || computedPath.spline.empty()) {
    return false;
  }

  // A hit test can always map the centerline into host space, so it takes the exact realization
  // of a non-scaling stroke under every CTM.
  const NonScalingStrokeMode mode =
      ResolveNonScalingStrokeMode(properties.vectorEffect.getOr(VectorEffect::None),
                                  worldFromEntity, /*geometryMustStayLocal=*/false);
  ShapeStrokeLengths lengths = ResolveShapeStrokeLengths(dataHandle, dataHandle, properties,
                                                         &computedPath, mode, worldFromEntity);
  if (!std::isfinite(lengths.width) || !(lengths.width > 0.0)) {
    return false;
  }

  std::optional<Path> hostCenterline;
  Vector2d strokePoint = point;
  if (mode == NonScalingStrokeMode::HostSpace) {
    hostCenterline = computedPath.spline.transformed(worldFromEntity);
    strokePoint = worldFromEntity.transformPosition(point);
  }
  const Path& centerline = hostCenterline ? *hostCenterline : computedPath.spline;

  StrokeStyle style = SolidStrokeStyle(properties, lengths.width);
  style.dashArray = std::move(lengths.dashArray);
  style.dashOffset = lengths.dashOffset;

  const double tolerance = StrokeHitFlattenTolerance(centerline.bounds(), lengths.width);
  const Path outline = centerline.strokeToFill(style, tolerance);
  if (outline.empty()) {
    return false;
  }
  return outline.isInside(strokePoint, FillRule::NonZero, tolerance);
}

}  // namespace donner::svg::components
