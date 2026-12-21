#pragma once
/// @file

#include "donner/base/Path.h"
#include "donner/svg/SVGGraphicsElement.h"

namespace donner::svg {

/**
 * Base class for all \ref elements_basic_shapes.
 *
 * This is the DOM base class for all basic shapes, such as \ref SVGCircleElement, \ref
 * SVGRectElement, \ref SVGPathElement, etc.
 */
class SVGGeometryElement : public SVGGraphicsElement {
  friend class parser::SVGParserImpl;

protected:
  /**
   * Internal constructor to create an SVGGeometryElement from an \ref EntityHandle.
   *
   * To create a geometry element, use the static \c Create methods on the derived class, such as
   * \ref SVGCircleElement::Create.
   *
   * @param handle EntityHandle to wrap.
   */
  explicit SVGGeometryElement(EntityHandle handle) : SVGGraphicsElement(handle) {}

public:
  /// Returns true if the given element type can be cast to \ref SVGGeometryElement.
  static constexpr bool IsBaseOf(ElementType type) {
    return type == ElementType::Circle || type == ElementType::Ellipse ||
           type == ElementType::Line || type == ElementType::Polygon ||
           type == ElementType::Polyline || type == ElementType::Rect || type == ElementType::Path;
  }

  /// Get the length of the path in user units. To override this value for `stroke-dasharray` and
  /// other path-offset-relative values, use \ref setPathLength.
  double computedPathLength() const;

  /// Get the path length override, if set. To get the computed path length, use \ref
  /// computedPathLength().
  std::optional<double> pathLength() const;

  /**
   * Set the path length override.
   *
   * @param value New path length to set, which will scale path-offset-relative values such as
   * stroke-dasharray. If unset, the path length will be calculated automatically.
   */
  void setPathLength(std::optional<double> value);

  /**
   * Get the computed path geometry as a \ref Path - a sequence of line segments, quadratic
   * and cubic Bezier curves that define the shape's outline. For `<path>` elements, this is parsed
   * from the `d` attribute; for shapes like `<circle>` and `<rect>`, the shape is converted to
   * equivalent path commands.
   *
   * @return The path geometry, or \c std::nullopt if the path data is empty or invalid.
   */
  std::optional<Path> computedSpline() const;

  /**
   * Get the bounding box of the element, in world coordinates. If this is an invalid shape, returns
   * \c std::nullopt.
   */
  std::optional<Box2d> worldBounds() const;

  /**
   * Returns true if \p point is inside the element's fill area, as SVG's `isPointInFill` defines
   * it.
   *
   * The point is in the element's user space, the coordinate system its geometry is authored in.
   * The area uses the element's computed `fill-rule`, closes open subpaths implicitly, and counts
   * points on the outline as inside. No other style property applies: the answer is the same
   * whether or not the element's fill paints.
   *
   * The geometry is computed even when the element is not rendered, for example inside `<defs>`
   * or under `display: none`, as SVG 2 asks; this follows the specification rather than browsers
   * that answer false for an element they do not lay out.
   *
   * @param point Point to test, in the element's user space.
   * @return False when either coordinate is infinite or NaN, or when the element has no geometry
   *   (where the DOM method throws `InvalidStateError` for an empty path).
   */
  bool isPointInFill(const Vector2d& point) const;

  /**
   * Returns true if \p point is in or on the outline of the element's stroke, as SVG's
   * `isPointInStroke` defines it.
   *
   * The outline uses the element's computed `stroke-width`, `stroke-linecap`, `stroke-linejoin`,
   * `stroke-miterlimit`, `stroke-dasharray`, `stroke-dashoffset` and `vector-effect`, with dash
   * lengths scaled by the `pathLength` attribute as they are when the stroke is drawn. No other
   * style property applies: the answer is the same whether or not the element's stroke paints.
   *
   * The geometry is computed even when the element is not rendered, for example inside `<defs>`
   * or under `display: none`, as SVG 2 asks; this follows the specification rather than browsers
   * that answer false for an element they do not lay out.
   *
   * @param point Point to test, in the element's user space.
   * @return False when either coordinate is infinite or NaN, when the element has no geometry
   *   (where the DOM method throws `InvalidStateError` for an empty path), or when the stroke width
   *   is zero.
   */
  bool isPointInStroke(const Vector2d& point) const;

  /**
   * Returns the point at \p distance along the element's path, as SVG's `getPointAtLength`
   * defines it.
   *
   * \p distance is in user units and is clamped to `[0, total length]`, so a negative
   * distance returns the start of the path and a distance past the end returns its end. Like
   * \ref computedPathLength, the `pathLength` attribute is not taken into account.
   *
   * @param distance Distance along the path, in user units.
   * @return The point in the element's user space, or \c std::nullopt when the element has no
   *   geometry (where the DOM method throws `InvalidStateError` for an empty path), when its length
   * cannot be measured, or when \p distance is NaN or infinite (the DOM method accepts only finite
   * values).
   */
  std::optional<Vector2d> getPointAtLength(double distance) const;

protected:
  /**
   * Invalidates the computed shape for this element, should be called when the shape geometry
   * changes.
   */
  void invalidate();
};

}  // namespace donner::svg
