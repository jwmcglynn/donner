#include "donner/svg/components/shape/StrokeGeometry.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <span>

#include "donner/base/MathUtils.h"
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

/// Resolves the effective authored `path-length` for \p dataHandle, with CSS `path-length`
/// (including `none`, `initial`, `unset`) overriding the `pathLength` XML attribute.
std::optional<double> ResolveAuthoredPathLength(EntityHandle dataHandle,
                                                const PropertyRegistry& properties) {
  if (properties.pathLength.isSpecified()) {
    return properties.pathLength.get();
  }
  return PresentedPathLength(*dataHandle.registry(), dataHandle.entity());
}

double SmallestPositiveNonPercentDash(double dashOffsetPx, bool dashOffsetIsPercent,
                                      const std::optional<StrokeDasharray>& dashArray,
                                      StrokeLengthResolver& toPixels) {
  double minPositive = std::numeric_limits<double>::infinity();
  if (!dashOffsetIsPercent && std::abs(dashOffsetPx) > 0.0) {
    minPositive = std::min(minPositive, std::abs(dashOffsetPx));
  }
  if (!dashArray) {
    return minPositive;
  }
  for (const Lengthd& dashLength : *dashArray) {
    if (!dashLength.usesPercentage()) {
      const double px = toPixels(dashLength);
      if (px > 0.0) {
        minPositive = std::min(minPositive, px);
      }
    }
  }
  return minPositive;
}

/// Computes the scaling factor applied to non-percentage stroke dash/offset lengths for
/// \p authoredPathLength on a path of \p actualLength. Returns 1.0 when `pathLength` is `none`
/// or the path has zero length. When `pathLength == 0`, returns a finite scale large enough that
/// the smallest positive non-percentage distance exceeds \p actualLength while preserving relative
/// proportions between dashes and `stroke-dashoffset`.
double ComputeStrokePathLengthScale(std::optional<double> authoredPathLength, double actualLength,
                                    double dashOffsetPx, bool dashOffsetIsPercent,
                                    const std::optional<StrokeDasharray>& dashArray,
                                    StrokeLengthResolver& toPixels) {
  if (!authoredPathLength.has_value() || actualLength <= 0.0) {
    return 1.0;
  }
  if (*authoredPathLength > 0.0 && !NearZero(*authoredPathLength)) {
    return actualLength / *authoredPathLength;
  }
  const double minPositive =
      SmallestPositiveNonPercentDash(dashOffsetPx, dashOffsetIsPercent, dashArray, toPixels);
  return std::isfinite(minPositive) ? (actualLength * 2.0 + 1.0) / minPositive : 1.0;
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

/// Collects one subpath at a time and appends its segments near a point to a path.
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
    Path::Verb verb;
    Vector2d start;
    std::array<Vector2d, 3> points;
    bool near;
  };

  void addSegment(Path::Verb verb, std::span<const Vector2d> points) {
    Segment segment{.verb = verb, .start = current_, .points = {}, .near = false};
    Box2d hull = Box2d::CreateEmpty(current_);
    for (std::size_t i = 0; i < points.size(); ++i) {
      segment.points[i] = points[i];
      hull.addPoint(points[i]);
    }
    segment.near = hull.inflatedBy(distance_).contains(point_);
    segments_.push_back(segment);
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
    if (closed && segments_.empty() && hasMoveTo_) {
      addLineToStart();
      closed = false;
    }
    if (std::ranges::all_of(segments_, &Segment::near)) {
      appendSubpath(closed);
    } else {
      appendNearRuns(closed);
    }
    segments_.clear();
  }

  void addLineToStart() { addSegment(Path::Verb::LineTo, std::span(&start_, 1)); }

  void appendSubpath(bool closed) {
    if (segments_.empty()) {
      return;
    }
    builder_.moveTo(segments_.front().start);
    for (const Segment& segment : segments_) {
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
      first = static_cast<std::size_t>(std::ranges::find(segments_, false, &Segment::near) -
                                       segments_.begin());
    }
    bool connected = false;
    for (std::size_t i = 0; i < segments_.size(); ++i) {
      const Segment& segment = segments_[(first + i) % segments_.size()];
      if (segment.near) {
        if (!connected) {
          builder_.moveTo(segment.start);
        }
        append(segment);
      }
      connected = segment.near;
    }
  }

  Vector2d point_;
  double distance_;
  Vector2d start_;
  Vector2d current_;
  bool hasMoveTo_ = false;
  std::vector<Segment> segments_;
  PathBuilder builder_;
};

bool IsFinite(const Vector2d& point) {
  return std::isfinite(point.x) && std::isfinite(point.y);
}

}  // namespace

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
  const Box2d viewBox = LayoutSystem().getViewBox(dataHandle);
  StrokeLengthResolver toPixels(styleHandle, viewBox);

  ShapeStrokeLengths lengths;
  lengths.width = toPixels(properties.strokeWidth.get().value());

  const std::optional<double> authoredPathLength =
      ResolveAuthoredPathLength(dataHandle, properties);
  const double actualLength = (authoredPathLength.has_value() && computedPath != nullptr)
                                  ? computedPath->localPathLength()
                                  : 0.0;

  const Lengthd rawDashOffset = properties.strokeDashoffset.get().value();
  const double rawDashOffsetPx = toPixels(rawDashOffset);
  const bool dashOffsetIsPercent = rawDashOffset.usesPercentage();
  const std::optional<StrokeDasharray> dashArray = properties.strokeDasharray.get();

  const double pathLengthScale = ComputeStrokePathLengthScale(
      authoredPathLength, actualLength, rawDashOffsetPx, dashOffsetIsPercent, dashArray, toPixels);

  lengths.dashOffset = dashOffsetIsPercent ? rawDashOffsetPx : rawDashOffsetPx * pathLengthScale;
  if (dashArray) {
    lengths.dashArray.reserve(dashArray->size());
    for (const Lengthd& dashLength : *dashArray) {
      const double px = toPixels(dashLength);
      lengths.dashArray.push_back(dashLength.usesPercentage() ? px : px * pathLengthScale);
    }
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

  return lengths;
}

bool IsPointInFillArea(const Path& path, FillRule fillRule, const Vector2d& point) {
  if (!IsFinite(point) || path.empty()) {
    return false;
  }
  const double tolerance = kRelativeBoundaryTolerance * Extent(path.bounds());
  return path.isInside(point, fillRule, tolerance);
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

double StrokeHitFlattenTolerance(const Path& centerline, const Box2d& bounds, double width) {
  const std::span<const Vector2d> points = centerline.points();
  double smallestFeature = width;
  for (const Path::Command& command : centerline.commands()) {
    const bool isCubic = command.verb == Path::Verb::CurveTo;
    if ((!isCubic && command.verb != Path::Verb::QuadTo) || command.pointIndex == 0) {
      continue;
    }
    Box2d hull = Box2d::CreateEmpty(points[command.pointIndex - 1]);
    for (const Vector2d& point : points.subspan(command.pointIndex, isCubic ? 3 : 2)) {
      hull.addPoint(point);
    }
    if (const double extent = Extent(hull); extent > 0.0) {
      smallestFeature = std::min(smallestFeature, extent);
    }
  }
  return std::max(kStrokeWidthFlattenFraction * smallestFeature,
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

  const double extent = Extent(centerline.bounds()) + lengths.width;
  const double tolerance =
      std::max(kStrokeWidthFlattenFraction * lengths.width, kRelativeFlattenFloor * extent);
  const Path outline = centerline.strokeToFill(style, tolerance);
  if (outline.empty()) {
    return false;
  }
  return outline.isInside(strokePoint, FillRule::NonZero, tolerance);
}

}  // namespace donner::svg::components
