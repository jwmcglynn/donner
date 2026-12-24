#pragma once
/// @file

#include <optional>
#include <string_view>
#include <vector>

#include "donner/base/Box.h"
#include "donner/base/Length.h"
#include "donner/base/Transform.h"
#include "donner/base/Vector2.h"
#include "donner/svg/SVGGraphicsElement.h"
#include "donner/svg/core/PreserveAspectRatio.h"

namespace donner::svg {

namespace components {

// Forward declaration
enum class RectMatch;

}  // namespace components

namespace parser {

// Forward declaration
class SVGParser;

}  // namespace parser

/**
 * @page xml_svg &lt;svg&gt;
 *
 * The root element of an SVG document.
 *
 * - DOM object: SVGSVGElement
 * - SVG2 spec: https://www.w3.org/TR/SVG2/struct.html#SVGElement
 *
 * The `<svg>` element is the container for everything drawn in SVG. It is usually the root of
 * a standalone `.svg` file or the outermost SVG tag inside an HTML document, but it can also be
 * nested inside another `<svg>` to create an embedded sub-viewport with its own coordinate
 * system. Every drawable element - shapes, groups, text, images - must live inside an `<svg>`.
 *
 * A `<svg>` has two related but distinct sizes. The `width` and `height` attributes set its
 * **size on the page** (the rectangle it occupies in the parent layout, measured in CSS
 * pixels). The optional `viewBox` attribute sets its **internal coordinate system**: a
 * rectangle in "user units" that gets mapped onto that on-page rectangle. By separating the
 * two, you can author graphics in a convenient coordinate system (say, `0 0 1000 1000`) and
 * have them scale cleanly to any display size, with `preserveAspectRatio` controlling how the
 * content is fit when the aspect ratios differ.
 *
 * It can contain any number of child elements, such as \ref elements_basic_shapes,
 * \ref elements_painting, \ref elements_text, \ref elements_filters, and
 * \ref elements_structural.
 *
 * ```xml
 * <svg width="300" height="200" viewBox="0 0 100 100">
 *   <circle cx="50" cy="50" r="40" fill="crimson" />
 * </svg>
 * ```
 *
 * The `width` and `height` attributes define the size of the SVG on the page, while `viewBox`
 * defines the user coordinate system that child elements are drawn in. The diagram below shows
 * a `<svg width="280" height="180" viewBox="0 0 100 100">`. With the default
 * `preserveAspectRatio="xMidYMid meet"`, the square `viewBox` scales uniformly into a centered
 * 180-by-180 region, leaving 50 pixels of horizontal space on each side.
 *
 * \htmlonly
 * <svg id="xml_svg" width="320" height="220" viewBox="0 -6 320 226"
 *      style="background-color: white">
 *   <style>
 *     #xml_svg text { font-size: 13px; font-weight: bold; fill: black }
 *     #xml_svg line { stroke: black; stroke-width: 1.5; stroke-dasharray: 5,3 }
 *     #xml_svg .axis { stroke: #c33; stroke-width: 1.5; stroke-dasharray: 0 }
 *     #xml_svg rect.canvas { fill: none; stroke: black; stroke-width: 2 }
 *     #xml_svg rect.viewbox { fill: none; stroke: #2563eb; stroke-width: 1.5; stroke-dasharray: 5,3
 * }
 *   </style>
 *   <defs>
 *     <marker id="xml_svg_arrow" viewBox="0 0 10 10" refX="9" refY="5" markerWidth="6" markerHeight="6" orient="auto">
 *       <path d="M 0 0 L 10 5 L 0 10 z" fill="#c33" />
 *     </marker>
 *   </defs>
 *
 *   <rect class="canvas" x="20" y="20" width="280" height="180" />
 *   <rect class="viewbox" x="70" y="20" width="180" height="180" />
 *   <circle cx="160" cy="110" r="72" fill="crimson" fill-opacity="0.8" />
 *
 *   <line x1="20" y1="10" x2="300" y2="10" />
 *   <text x="145" y="8">width</text>
 *   <line x1="10" y1="20" x2="10" y2="200" />
 *   <text x="14" y="115" transform="rotate(-90 14 115)">height</text>
 *
 *   <line class="axis" x1="70" y1="20" x2="110" y2="20" marker-end="url(#xml_svg_arrow)" />
 *   <line class="axis" x1="70" y1="20" x2="70" y2="60" marker-end="url(#xml_svg_arrow)" />
 *   <text x="78" y="35" fill="#c33">x</text>
 *   <text x="78" y="60" fill="#c33">y</text>
 *   <text x="205" y="195" fill="#2563eb">(100,100)</text>
 * </svg>
 * \endhtmlonly
 *
 * | Attribute | Default | Description  |
 * | --------: | :-----: | :----------- |
 * | `x`       | `0`     | Top-left X coordinate of the SVG viewport. |
 * | `y`       | `0`     | Top-left Y coordinate of the SVG viewport. |
 * | `width`   | unspecified | Optional viewport width. The DOM returns `std::nullopt` when absent; layout uses the CSS default sizing algorithm. |
 * | `height`  | unspecified | Optional viewport height. The DOM returns `std::nullopt` when absent; layout uses the CSS default sizing algorithm. |
 * | `viewBox` | (none)  | Rectangle in userspace that the SVG viewport is mapped to. |
 * | `preserveAspectRatio` | `xMidYMid meet` | How to scale the SVG viewport to fit the SVG content. |
 * | `transform` | (none) | Transformation matrix to apply to SVG content. |
 */

/**
 * DOM object for a \ref xml_svg element.
 *
 * ```xml
 * <svg width="300" height="300" style="background-color: white">
 *   <!-- ... -->
 * </svg>
 * ```
 *
 * | Attribute | Default | Description  |
 * | --------: | :-----: | :----------- |
 * | `x`       | `0`     | Top-left X coordinate of the SVG viewport. |
 * | `y`       | `0`     | Top-left Y coordinate of the SVG viewport. |
 * | `width`   | unspecified | Optional viewport width. The DOM returns `std::nullopt` when absent; layout uses the CSS default sizing algorithm. |
 * | `height`  | unspecified | Optional viewport height. The DOM returns `std::nullopt` when absent; layout uses the CSS default sizing algorithm. |
 * | `viewBox` | (none)  | Rectangle in userspace that the SVG viewport is mapped to. |
 * | `preserveAspectRatio` | `xMidYMid meet` | How to scale the SVG viewport to fit the SVG content. |
 * | `transform` | (none) | Transformation matrix to apply to SVG content. |
 */
class SVGSVGElement : public SVGGraphicsElement {
  friend class SVGDocument;
  friend class details::ElementFactory;

protected:
  /// Create an SVGSVGElement wrapper from an entity.
  explicit SVGSVGElement(EntityHandle handle) : SVGGraphicsElement(handle) {}

  /**
   * Create a new \ref xml_svg element on an existing \ref Entity.
   *
   * @param handle Entity handle.
   * @param userAgentStylesheet Optional user-agent stylesheet override; empty uses the default.
   */
  static SVGSVGElement CreateOn(EntityHandle handle, std::string_view userAgentStylesheet = {});

public:
  /// Element type.
  static constexpr ElementType Type = ElementType::SVG;
  /// XML tag name, \ref xml_svg.
  static constexpr std::string_view Tag{"svg"};

  static_assert(SVGGraphicsElement::IsBaseOf(Type));

  /**
   * Create a new \ref xml_svg element.
   *
   * @param document Containing document.
   */
  static SVGSVGElement Create(SVGDocument& document) {
    DocumentMutationBatch mutation = CreateElementMutationBatch(document);
    DocumentWriteAccess& access = mutation.access();
    SVGSVGElement result = CreateOn(CreateEmptyEntity(access));
    return result;
  }

  /**
   * Get the top-left X coordinate of the SVG viewport.
   */
  Lengthd x() const;

  /**
   * Get the top-left Y coordinate of the SVG viewport.
   */
  Lengthd y() const;

  /**
   * Get the width of the SVG viewport, if specified.
   */
  std::optional<Lengthd> width() const;

  /**
   * Get the height of the SVG viewport, if specified.
   */
  std::optional<Lengthd> height() const;

  /**
   * Get the computed X coordinate: the current CSS cascade applied, with animation as of the last
   * render. On the outermost `svg` element, `x` and `y` have no effect on rendering.
   *
   * @return Coordinate value.
   */
  Lengthd computedX() const;

  /**
   * Get the computed Y coordinate: the current CSS cascade applied, with animation as of the last
   * render. On the outermost `svg` element, `x` and `y` have no effect on rendering.
   *
   * @return Coordinate value.
   */
  Lengthd computedY() const;

  /**
   * Get the computed width: the current CSS cascade applied, with animation as of the last
   * render.
   *
   * @return Width value, or \c std::nullopt if the computed value is `auto`.
   */
  std::optional<Lengthd> computedWidth() const;

  /**
   * Get the computed height: the current CSS cascade applied, with animation as of the last
   * render.
   *
   * @return Height value, or \c std::nullopt if the computed value is `auto`.
   */
  std::optional<Lengthd> computedHeight() const;

  /**
   * Get the rectangle in userspace that the SVG viewport is mapped to.
   */
  std::optional<Box2d> viewBox() const;

  /**
   * Get how to scale the SVG viewport to fit the SVG content.
   */
  PreserveAspectRatio preserveAspectRatio() const;

  /**
   * Set the top-left X coordinate of the SVG viewport.
   *
   * @param value Coordinate value.
   */
  void setX(Lengthd value);

  /**
   * Set the top-left Y coordinate of the SVG viewport.
   *
   * @param value Coordinate value.
   */
  void setY(Lengthd value);

  /**
   * Set the width of the SVG viewport.
   *
   * @param value Dimension value.
   */
  void setWidth(std::optional<Lengthd> value);

  /**
   * Set the height of the SVG viewport.
   *
   * @param value Dimension value.
   */
  void setHeight(std::optional<Lengthd> value);

  /**
   * Set the viewBox rectangle in userspace that the SVG viewport is mapped to.
   *
   * @param viewBox Rectangle in userspace.
   */
  void setViewBox(std::optional<Box2d> viewBox);

  /**
   * Set the viewBox rectangle in userspace that the SVG viewport is mapped to.
   *
   * @param x Top-left X coordinate.
   * @param y Top-left Y coordinate.
   * @param width Width.
   * @param height Height.
   */
  void setViewBox(double x, double y, double width, double height) {
    setViewBox(Box2d::FromXYWH(x, y, width, height));
  }

  /**
   * Set how to scale the SVG viewport to fit the SVG content.
   *
   * @param preserveAspectRatio Preserve aspect ratio.
   */
  void setPreserveAspectRatio(PreserveAspectRatio preserveAspectRatio);

  /**
   * @name Zoom and pan
   *
   * An additional transform that a viewer can apply to the whole document without editing it. It
   * maps a point `p` of the rendered canvas to `p * currentScale() + currentTranslate()`, after the
   * outermost `svg` element's `viewBox` and `transform`, and applies to rendering, \ref getCTM,
   * \ref getScreenCTM and \ref SVGDocument::canvasFromDocumentTransform, whose inverse maps a
   * canvas point to the document point that \ref DonnerController tests. The canvas size does not
   * change, and neither do the element's attributes. If the outermost `svg` clips its overflow, the
   * clip stays where it is while the content moves.
   *
   * ```
   * // Zoom to 200% around the canvas point (100, 50).
   * SVGSVGElement svg = document.svgElement();
   * svg.setCurrentScale(2.0);
   * svg.setCurrentTranslate(Vector2d(100, 50) * (1.0 - 2.0));
   * ```
   *
   * Only the outermost `svg` element of the document has a zoom and pan. On any other `svg`, the
   * getters return a scale of 1 and a translation of 0, and the setters do nothing (where writing
   * to the point that the DOM's `currentTranslate` returns throws `NoModificationAllowedError`).
   *
   * @see https://www.w3.org/TR/SVG2/struct.html#InterfaceSVGSVGElement
   * @{
   */

  /// Get the zoom factor, 1 by default.
  double currentScale() const;

  /**
   * Set the zoom factor. The translation does not change, so this scales around the canvas origin.
   *
   * A factor of 0 hides the document, and so does one too large for the resulting matrix to be
   * finite. \ref SVGDocument::canvasFromDocumentTransform then has no inverse. A negative factor
   * mirrors the document on both axes.
   *
   * @param scale Zoom factor. A value that is NaN or infinite is ignored (where the DOM throws
   *   `TypeError`).
   */
  void setCurrentScale(double scale);

  /// Get the pan offset in canvas coordinates, 0 by default.
  Vector2d currentTranslate() const;

  /**
   * Set the pan offset.
   *
   * @param translate Offset in canvas coordinates, not scaled by \ref currentScale. If a coordinate
   *   is NaN or infinite, the call is ignored. The point in the DOM is a `DOMPoint`, which accepts
   *   such a coordinate without an exception.
   */
  void setCurrentTranslate(const Vector2d& translate);

  /// @}

  /**
   * Find the first descendant of this `<svg>` element, in document order, whose `id` is exactly
   * \p id. Only this element's own subtree is searched, and the element itself is not a candidate,
   * unlike \ref SVGDocument::getElementById, which searches the whole document and can return the
   * root `<svg>`. Elements inside `<use>` shadow trees are never returned.
   *
   * ```
   * std::optional<SVGElement> icon = nestedSvg.getElementById("icon");
   * ```
   *
   * As in \ref SVGDocument::getElementById, \p id is compared literally, so characters that are
   * special in CSS need no escaping.
   *
   * @param id Element id to find. An empty id matches nothing.
   * @return The first descendant with that id, or `std::nullopt` if none exists.
   */
  std::optional<SVGElement> getElementById(std::string_view id) const;

  /**
   * @name Rectangle queries
   *
   * Find graphics elements below this `svg` by their rendered content, matching the SVG DOM
   * methods of the same names.
   *
   * **Coordinate space:** `rect` is in the coordinate system that this `svg` element is placed in,
   * outside its own `viewBox`. For the outermost `svg` that is the viewport: canvas pixels, before
   * the element's own `transform` and the document's zoom and pan. For a nested `svg` it is the
   * user space of its parent, so the nested element's `x`, `y`, `viewBox` and `transform` all apply
   * to its content. SVG 2 only says "the current 'svg' element's coordinate system"; this follows
   * Chromium.
   *
   * **What is tested:** the area that `pointer-events` makes sensitive on each shape, `image` and
   * `text`, and on each `foreignObject` that has a frame to show. By default that is the painted
   * fill and stroke of visible elements. Content of `svg`, `g`, `a` and `switch` is searched. A
   * `use` is returned itself, once, if any of its content matches. Content that does not render,
   * such as in `defs` or under `display: none`, never matches.
   *
   * **Limits, shared with point queries (issue #1233):** clipping is ignored, and a `text` element
   * is tested as one box around its ink instead of as character cells. The gaps of a dashed stroke
   * count as part of it.
   *
   * A `use` of an element in another file never matches.
   *
   * Edges are tested to within a tenth of a unit of the rectangle's space, and curved parts of a
   * stroke are approximated to within a quarter of a unit of the element's own space.
   *
   * Contours without area, or that cancel each other under `fill-rule`, are not part of the fill.
   * SVG 2 only counts the area that is sensitive to pointer events; Chromium tests the bounds of
   * all contours instead. This is exact with up to about 800 lines or 400 curves of one path near
   * the rectangle, or in the whole path for enclosure, and with fewer if the contours there are
   * much longer. Beyond that, or if curves nearly coincide, such contours may still count, and a
   * rectangle in a gap of the path may intersect it. Such contours also count if they are closer
   * than a hundredth of a unit to a filled area.
   *
   * A rectangle with zero width or height is tested as a line or a point. A rectangle with a
   * negative or non-finite size matches nothing.
   * @{
   */

  /**
   * Get the elements whose rendered content lies at least partly inside a rectangle.
   *
   * @param rect Rectangle to test, in the space described above.
   * @param referenceElement If set, return only elements that have this element as an ancestor.
   * @return Matching elements in document order.
   */
  std::vector<SVGGraphicsElement> getIntersectionList(
      const Box2d& rect, const std::optional<SVGElement>& referenceElement = std::nullopt) const;

  /**
   * Get the elements whose rendered content lies fully inside a rectangle.
   *
   * @param rect Rectangle to test, in the space described above.
   * @param referenceElement If set, return only elements that have this element as an ancestor.
   * @return Matching elements in document order.
   */
  std::vector<SVGGraphicsElement> getEnclosureList(
      const Box2d& rect, const std::optional<SVGElement>& referenceElement = std::nullopt) const;

  /**
   * Check whether \ref getIntersectionList would return \p element or, for a container, every
   * graphics element inside it.
   *
   * Inside a container, definitions such as `defs` and the branches that a `switch` did not choose
   * are skipped, but an element hidden in another way, such as by `display: none`, does not match.
   *
   * @param element Element to check.
   * @param rect Rectangle to test, in the space described above.
   * @return False if \p element holds no graphics elements, or is neither this `svg` nor inside it.
   */
  bool checkIntersection(const SVGElement& element, const Box2d& rect) const;

  /**
   * Check whether \ref getEnclosureList would return \p element or, for a container, every
   * graphics element inside it.
   *
   * Inside a container, definitions such as `defs` and the branches that a `switch` did not choose
   * are skipped, but an element hidden in another way, such as by `display: none`, does not match.
   *
   * @param element Element to check.
   * @param rect Rectangle to test, in the space described above.
   * @return False if \p element holds no graphics elements, or is neither this `svg` nor inside it.
   */
  bool checkEnclosure(const SVGElement& element, const Box2d& rect) const;

  /// @}

private:
  /// Change the document's zoom and pan if this is the outermost `svg`. An unset value is kept.
  void setZoomAndPan(std::optional<double> scale, std::optional<Vector2d> translate);

  /// Descendants whose content matches \p rect, limited to those of \p referenceElement if set.
  std::vector<SVGGraphicsElement> elementsMatchingRect(
      const Box2d& rect, const std::optional<SVGElement>& referenceElement,
      components::RectMatch match) const;

  /// Whether \p element holds graphics elements and all of them match \p rect.
  bool allContentMatchesRect(const SVGElement& element, const Box2d& rect,
                             components::RectMatch match) const;

  /// Bring the render tree up to date for a rectangle query.
  /// @return Transform from document space to the space of \p rect, or `std::nullopt` if nothing
  ///   can match.
  std::optional<Transform2d> prepareRectQuery(const Box2d& rect) const;
};

}  // namespace donner::svg
