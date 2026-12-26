#pragma once
/// @file

#include <optional>
#include <vector>

#include "donner/base/Box.h"
#include "donner/base/EcsRegistry.h"
#include "donner/base/FillRule.h"
#include "donner/base/Length.h"
#include "donner/base/Path.h"
#include "donner/base/RelativeLengthMetrics.h"
#include "donner/base/Transform.h"
#include "donner/base/Vector2.h"
#include "donner/svg/components/shape/ComputedPathComponent.h"
#include "donner/svg/core/NonScalingStroke.h"
#include "donner/svg/properties/PropertyRegistry.h"

namespace donner::svg::components {

/// Resolves stroke widths, dashes and offsets in the rendered occurrence's coordinate system.
class StrokeLengthResolver {
public:
  /**
   * Constructor.
   *
   * @param style Entity whose font metrics resolve font-relative lengths.
   * @param viewBox Viewport that percentages and viewport-relative lengths resolve against.
   * @param scale Factor applied to every resolved length.
   */
  StrokeLengthResolver(EntityHandle style, const Box2d& viewBox, double scale = 1.0)
      : style_(style), viewBox_(viewBox), scale_(scale) {}

  /// Resolves \p length to user units, multiplied by the scale.
  double operator()(const Lengthd& length);

private:
  EntityHandle style_;
  Box2d viewBox_;
  double scale_;
  std::optional<FontMetrics> metrics_;
};

/// A shape's stroke lengths in the space its centerline is stroked in.
struct ShapeStrokeLengths {
  double width = 0.0;             ///< `stroke-width`.
  std::vector<double> dashArray;  ///< `stroke-dasharray`; empty when solid.
  double dashOffset = 0.0;        ///< `stroke-dashoffset`.
};

/**
 * Resolves the author's length of a geometry element's path in user units, or `std::nullopt` if
 * there is none. The CSS `path-length` property, including `none`, overrides the `pathLength`
 * attribute.
 *
 * @param dataHandle Element that owns the geometry and the `pathLength` attribute.
 * @param styleHandle Element whose computed style is \p properties.
 * @param properties Computed style of \p styleHandle.
 */
std::optional<double> ResolveAuthorPathLength(EntityHandle dataHandle, EntityHandle styleHandle,
                                              const PropertyRegistry& properties);

/**
 * Resolves a shape's `stroke-width`, `stroke-dasharray` and `stroke-dashoffset` the way the
 * renderer strokes it.
 *
 * Dash lengths and the dash offset are scaled by the author path length, except percentages.
 * For `vector-effect: non-scaling-stroke` drawn in \ref NonScalingStrokeMode::ScaledLocal, all
 * three lengths are divided by the CTM's scale so the stroke reaches its authored size once the CTM
 * applies.
 *
 * @param dataHandle Element that owns the geometry and the `pathLength` attribute.
 * @param styleHandle Element whose computed style is \p properties. In a `<use>` this is the
 *   instance, whose viewport and font the lengths refer to.
 * @param properties Computed style of \p styleHandle.
 * @param computedPath The element's computed geometry, or null when it has none. Its length is
 *   measured only when a dashed stroke has an author path length.
 * @param mode How the stroke is realized under the CTM.
 * @param worldFromEntity The element's CTM.
 */
ShapeStrokeLengths ResolveShapeStrokeLengths(EntityHandle dataHandle, EntityHandle styleHandle,
                                             const PropertyRegistry& properties,
                                             const ComputedPathComponent* computedPath,
                                             NonScalingStrokeMode mode,
                                             const Transform2d& worldFromEntity);

/**
 * Returns the distance from the outline of a path that counts as on it, a tiny fraction of the size
 * of the path.
 *
 * @param pathBounds Bounds of the path.
 */
double FillBoundaryTolerance(const Box2d& pathBounds);

/**
 * Returns true if \p point is in or on the fill area of \p path under \p fillRule.
 *
 * Open subpaths are closed implicitly. A point counts as on the outline within a tolerance relative
 * to the path's size, not a fixed distance in user units.
 *
 * @param path Geometry in user space.
 * @param fillRule Computed `fill-rule`.
 * @param point Point to test, in the same space as \p path.
 */
bool IsPointInFillArea(const Path& path, FillRule fillRule, const Vector2d& point);

/**
 * Returns true if \p path fills some area at \p point. In contrast to \ref IsPointInFillArea, a
 * point on a line without area is not hit. A point on the edge of an area is.
 *
 * @param path Geometry in the space where the distance to the edge matters. An uneven scale would
 *   magnify the tolerance of a path before its transform.
 * @param fillRule Computed `fill-rule`.
 * @param point Point to test, in the same space as \p path.
 */
bool HasFillAtPoint(const Path& path, FillRule fillRule, const Vector2d& point);

/**
 * Returns the stroke style of \p properties without its dash pattern.
 *
 * @param properties Computed style supplying the cap, the join and the miter limit.
 * @param width Resolved stroke width, in the space of the path to stroke.
 */
StrokeStyle SolidStrokeStyle(const PropertyRegistry& properties, double width);

/**
 * Returns the segments of \p path whose bounds are within \p distance of \p point, or an empty path
 * when there are none.
 *
 * Adjacent segments stay connected and a subpath that is near in full stays closed, so where a
 * stroke's caps and joins reach at most \p distance from the path, stroking the result paints
 * \p point exactly when stroking \p path does. A subpath that is closed right after its start is
 * returned as a zero-length line, which paints the caps that the closed point has.
 *
 * @param path Path to stroke.
 * @param point Point to test, in the space of \p path.
 * @param distance Furthest that the stroke reaches from the path.
 */
Path PathPartNearPoint(const Path& path, const Vector2d& point, double distance);

/**
 * Returns the tolerance to flatten a path with before testing a point against the outline of its
 * stroke.
 *
 * The tolerance is relative to the stroke width, and \ref Path::strokeToFill reduces it for curves
 * smaller than the stroke. One millionth of the path's extent bounds it from below.
 *
 * @param bounds Bounds of the path to stroke.
 * @param width Stroke width, in the space of the path.
 */
double StrokeHitFlattenTolerance(const Box2d& bounds, double width);

/**
 * Returns true if \p point is in or on the outline of the stroke of \p path, built from
 * \p dataHandle's computed stroke properties as the renderer builds it.
 *
 * The outline is flattened with a tolerance relative to the stroke width and the path's size, so a
 * curved stroke is not approximated by a coarse polygon at any scale. The size term is a floor of
 * one millionth of the path's extent that keeps the outline within its point budget, so a stroke
 * narrower than about a thousandth of its path's extent is tested less exactly than a wider one.
 *
 * @param dataHandle Element that owns the geometry and the computed style.
 * @param properties Computed style of \p dataHandle.
 * @param computedPath The element's computed geometry, the stroke centerline in user space.
 * @param worldFromEntity Transform from the element's user space to the host coordinate space
 *   that `vector-effect: non-scaling-stroke` keeps the stroke width in, as the renderer composes
 *   it.
 * @param point Point to test, in user space.
 */
/**
 * Returns the transform from \p entity's user space to the host coordinate space that
 * `vector-effect` refers to, composed as the renderer composes it: the element's world transform,
 * followed by the root viewBox mapping and root transform when that world is the canvas.
 *
 * @param entity Element whose layout has been computed.
 */
Transform2d HostFromEntityTransform(EntityHandle entity);

bool IsPointInStrokeOutline(EntityHandle dataHandle, const PropertyRegistry& properties,
                            const ComputedPathComponent& computedPath,
                            const Transform2d& worldFromEntity, const Vector2d& point);

}  // namespace donner::svg::components
