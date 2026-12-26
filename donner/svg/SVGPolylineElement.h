#pragma once
/// @file

#include <vector>

#include "donner/svg/SVGGeometryElement.h"

namespace donner::svg {

/**
 * @page xml_polyline &lt;polyline&gt;
 *
 * Creates a set of connected straight line segments, using the `points` attribute.
 *
 * - DOM object: SVGPolylineElement
 * - SVG2 spec: https://www.w3.org/TR/SVG2/shapes.html#PolylineElement
 *
 * The `<polyline>` element draws an open sequence of connected straight-line segments, given a
 * list of vertex coordinates. Unlike \ref xml_polygon, a polyline is not automatically closed,
 * so it typically renders as a chain of strokes rather than a filled region. (You can still set
 * a `fill`, but the result is the path filled as if it were implicitly closed, which is rarely
 * what you want - for closed shapes use `<polygon>`.)
 *
 * Use `<polyline>` for line charts, breadcrumb trails, zig-zag connectors, or any multi-segment
 * path that should remain open.
 *
 * ```xml
 * <polyline points="50,50 250,50 150,150 250,250 50,250" />
 * ```
 *
 * \htmlonly
 * <svg id="xml_polyline" width="300" height="300" style="background-color: white">
 *   <style>
 *     #xml_polyline polyline {
 *       fill: none;
 *       stroke: black;
 *       stroke-width: 2px;
 *       marker-mid: url(#arrow);
 *     }
 *     #xml_polyline circle { fill: black; r: 3px }
 *     #xml_polyline text { font-size: 16px; font-weight: bold; color: black }
 *   </style>
 *   <polyline points="50,50 250,50 150,150 250,250 50,250" />
 *   <circle cx="50" cy="50" style="fill: red" />
 *   <text x="30" y="43">50,50</text>
 *   <path d="M0,0 L10,5 L0,10 Z" transform="translate(150,45)" fill="red" />
 *   <circle cx="250" cy="50" />
 *   <text x="230" y="43">250,50</text>
 *   <circle cx="150" cy="150" />
 *   <text x="160" y="155">150,150</text>
 *   <circle cx="250" cy="250" />
 *   <text x="230" y="268">250,250</text>
 *   <circle cx="50" cy="250" />
 *   <text x="30" y="268">50,250</text>
 * </svg>
 * \endhtmlonly
 *
 * | Attribute | Default | Description  |
 * | --------: | :-----: | :----------- |
 * | `points`  | (none)  | List of points to connect with line segments, see \ref poly_points. |
 */

/**
 * DOM object for a \ref xml_polyline element.
 *
 * The `points` attribute defines a list of points to connect with line segments.
 *
 * \htmlonly
 * <svg id="xml_polyline" width="300" height="300" style="background-color: white">
 *   <style>
 *     #xml_polyline polyline {
 *       fill: none;
 *       stroke: black;
 *       stroke-width: 2px;
 *       marker-mid: url(#arrow);
 *     }
 *     #xml_polyline circle { fill: black; r: 3px }
 *     #xml_polyline text { font-size: 16px; font-weight: bold; color: black }
 *   </style>
 *   <polyline points="50,50 250,50 150,150 250,250 50,250" />
 *   <circle cx="50" cy="50" style="fill: red" />
 *   <text x="30" y="43">50,50</text>
 *   <path d="M0,0 L10,5 L0,10 Z" transform="translate(150,45)" fill="red" />
 *   <circle cx="250" cy="50" />
 *   <text x="230" y="43">250,50</text>
 *   <circle cx="150" cy="150" />
 *   <text x="160" y="155">150,150</text>
 *   <circle cx="250" cy="250" />
 *   <text x="230" y="268">250,250</text>
 *   <circle cx="50" cy="250" />
 *   <text x="30" y="268">50,250</text>
 * </svg>
 * \endhtmlonly
 */
class SVGPolylineElement : public SVGGeometryElement {
  friend class details::ElementFactory;

protected:
  /// Create an SVGPolylineElement wrapper from an entity.
  explicit SVGPolylineElement(EntityHandle handle) : SVGGeometryElement(handle) {}

  /**
   * Internal constructor to create the element on an existing \ref Entity.
   *
   * @param handle Entity handle.
   */
  static SVGPolylineElement CreateOn(EntityHandle handle);

public:
  /// Element type.
  static constexpr ElementType Type = ElementType::Polyline;
  /// XML tag name, \ref xml_polyline.
  static constexpr std::string_view Tag{"polyline"};

  static_assert(SVGGeometryElement::IsBaseOf(Type));
  static_assert(SVGGraphicsElement::IsBaseOf(Type));

  /**
   * Create a new \ref xml_polyline element.
   *
   * @param document Containing document.
   */
  static SVGPolylineElement Create(SVGDocument& document) {
    DocumentMutationBatch mutation = CreateElementMutationBatch(document);
    DocumentWriteAccess& access = mutation.access();
    SVGPolylineElement result = CreateOn(CreateEmptyEntity(access));
    return result;
  }

  /**
   * Set the line points, which will be connected with straight line segments. Lists with more than
   * 16,384 points or any non-finite coordinate are ignored without modifying the element.
   *
   * @param value Points list.
   */
  void setPoints(std::vector<Vector2d> value);

  /**
   * Get the line points, which the polyline connects with straight line segments.
   *
   * The returned reference is a per-thread snapshot that the next `points()` call on any polyline
   * on the same thread overwrites. Copy the list to keep it.
   *
   * @return Points list.
   */
  const std::vector<Vector2d>& points() const;

  /**
   * Get the computed points of this polyline, with animation of the `points` attribute applied as
   * of the last render.
   *
   * @return Points list, as a copy.
   */
  std::vector<Vector2d> computedPoints() const;

private:
  void invalidate() const;
};

}  // namespace donner::svg
