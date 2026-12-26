#pragma once
/// @file

#include <cstddef>
#include <optional>

#include "donner/base/DomError.h"
#include "donner/base/Expected.h"
#include "donner/svg/SVGGeometryElement.h"

namespace donner::svg {

/**
 * @page xml_path &lt;path&gt;
 *
 * Defines a shape using a path, which can include straight lines, curves, and sub-paths.
 *
 * - DOM object: SVGPathElement
 * - SVG2 spec: https://www.w3.org/TR/SVG2/paths.html#PathElement
 *
 * The `<path>` element is the most flexible drawing primitive in SVG: it can describe any
 * 2D shape, from simple lines to complex curves and compound regions. The geometry is encoded
 * in a single `d` attribute written in a compact mini-language of commands - `M` to move the
 * pen, `L` to draw a line, `C` for cubic Bezier curves, `A` for elliptical arcs, `Z` to close
 * a sub-path, and more. See \ref path_data for the full command reference.
 *
 * Every other basic shape (`<rect>`, `<circle>`, `<ellipse>`, `<line>`, `<polygon>`,
 * `<polyline>`) can be expressed as a `<path>`; the basic shapes are just convenient shorthand.
 * Reach for `<path>` when you need curves, compound shapes (holes, disjoint regions), or the
 * output of a vector drawing tool.
 *
 * ```xml
 * <path d="M 40 50 V 250 C 100 100 115 75 190 125" />
 * ```
 *
 * \htmlonly
 * <svg id="xml_path" width="300" height="300" style="background-color: white">
 *   <style>
 *     #xml_path text { font-size: 16px; font-weight: bold; color: black }
 *     #xml_path path { stroke-width: 2px; stroke: black; fill: none }
 *     #xml_path circle { r: 3px; fill: black }
 *     #xml_path line { stroke-width: 2px; stroke: red; stroke-dasharray: 6,4 }
 *   </style>
 *   <path d="M 40 50 V 250 C 100 100 115 75 190 125" />
 *   <circle cx="40" cy="50" style="fill: red" />
 *   <text x="50" y="53">M 40 50</text>
 *   <polygon points="0,0 5,10 10,0" transform="translate(35,150)" fill="red" />
 *   <circle cx="40" cy="250" />
 *   <text x="50" y="253">V 250</text>
 *   <circle cx="190" cy="125" />
 *   <line x1="40" y1="250" x2="100" y2="100" />
 *   <line x1="115" y1="75" x2="190" y2="125" />
 *   <circle cx="100" cy="100" />
 *   <circle cx="115" cy="75" />
 *   <text x="200" y="128">C 100 100</text>
 *   <text x="200" y="148">115 75</text>
 *   <text x="200" y="168">190 125</text>
 * </svg>
 * \endhtmlonly
 *
 * | Attribute | Default | Description  |
 * | --------: | :-----: | :----------- |
 * | `d`       | (none)  | Path data, see \ref path_data. |
 */

/**
 * DOM object for a \ref xml_path element.
 *
 * Use the `d` attribute to define the path, see \ref path_data for the syntax.
 *
 * Example path:
 * ```
 * M 40 50 V 250 C 100 100 115 75 190 125
 * ```
 *
 * \htmlonly
 * <svg id="xml_path" width="300" height="300" style="background-color: white">
 *   <style>
 *     #xml_path text { font-size: 16px; font-weight: bold; color: black }
 *     #xml_path path { stroke-width: 2px; stroke: black; fill: none }
 *     #xml_path circle { r: 3px; fill: black }
 *     #xml_path line { stroke-width: 2px; stroke: red; stroke-dasharray: 6,4 }
 *   </style>
 *   <path d="M 40 50 V 250 C 100 100 115 75 190 125" />
 *   <circle cx="40" cy="50" style="fill: red" />
 *   <text x="50" y="53">M 40 50</text>
 *   <polygon points="0,0 5,10 10,0" transform="translate(35,150)" fill="red" />
 *   <circle cx="40" cy="250" />
 *   <text x="50" y="253">V 250</text>
 *   <circle cx="190" cy="125" />
 *   <line x1="40" y1="250" x2="100" y2="100" />
 *   <line x1="115" y1="75" x2="190" y2="125" />
 *   <circle cx="100" cy="100" />
 *   <circle cx="115" cy="75" />
 *   <text x="200" y="128">C 100 100</text>
 *   <text x="200" y="148">115 75</text>
 *   <text x="200" y="168">190 125</text>
 * </svg>
 * \endhtmlonly
 */
class SVGPathElement : public SVGGeometryElement {
  friend class details::ElementFactory;

private:
  /// Create an SVGPathElement wrapper from an entity.
  explicit SVGPathElement(EntityHandle handle) : SVGGeometryElement(handle) {}

  /**
   * Internal constructor to create the element on an existing \ref Entity.
   *
   * @param handle Entity handle.
   */
  static SVGPathElement CreateOn(EntityHandle handle);

public:
  /// Element type.
  static constexpr ElementType Type = ElementType::Path;
  /// XML tag name, \ref xml_path.
  static constexpr std::string_view Tag{"path"};

  static_assert(SVGGeometryElement::IsBaseOf(Type));
  static_assert(SVGGraphicsElement::IsBaseOf(Type));

  /**
   * Create a new \ref xml_path element.
   *
   * @param document Containing document.
   */
  static SVGPathElement Create(SVGDocument& document) {
    DocumentMutationBatch mutation = CreateElementMutationBatch(document);
    DocumentWriteAccess& access = mutation.access();
    SVGPathElement result = CreateOn(CreateEmptyEntity(access));
    return result;
  }

  /**
   * Get the path data string, see \ref path_data.
   */
  RcString d() const;

  /**
   * Set the path data string, see \ref path_data.
   *
   * @param d New path data string.
   */
  void setD(RcString d);

  /**
   * Set the path spline by serializing it to the `d` attribute so \ref d(), `getAttribute("d")`,
   * and document source stay in sync. Splines exceeding 131,072 commands, exceeding 262,144 points,
   * or containing any non-finite coordinate are ignored without modifying the element.
   *
   * @param spline Path spline.
   */
  void setSpline(const Path& spline);

  /**
   * Find the path command that is \p distance along the path, as `getPathSegmentAtLength` of the
   * SVG Paths draft defines it.
   *
   * A distance on the boundary of two commands gives the earlier one, and zero gives the leading
   * MoveTo. Like \ref getPointAtLength, the `pathLength` attribute is not taken into account.
   *
   * The result is a command of \ref computedSpline, not of the path data as written: relative
   * commands are absolute there, and an arc is several curves.
   *
   * ```
   * const std::optional<Path> spline = path.computedSpline();
   * const Expected<std::optional<std::size_t>, DomError> index = path.getPathSegmentAtLength(10.0);
   * if (index.has_value() && index->has_value()) {
   *   const Path::Command& command = spline->commands()[index->value()];
   * }
   * ```
   *
   * @param distance Distance along the path in user units, clamped to `[0, total length]`.
   * @return Index into the commands of \ref computedSpline, or \c std::nullopt when the element has
   *   no geometry, where the draft returns `null`. The errors are `TypeError` when \p distance is
   *   NaN or infinite, and `InvalidStateError` when the path cannot be measured, as for
   *   \ref getPointAtLength.
   * @see https://svgwg.org/specs/paths/#InterfaceSVGPathElement
   */
  Expected<std::optional<std::size_t>, DomError> getPathSegmentAtLength(double distance) const;
};

}  // namespace donner::svg
