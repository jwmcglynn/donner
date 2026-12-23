#pragma once
/// @file

#include <vector>

#include "donner/base/Transform.h"
#include "donner/svg/SVGElement.h"
#include "donner/svg/core/ClipPathUnits.h"
#include "donner/svg/core/TransformFunction.h"

namespace donner::svg {

/**
 * @page xml_clipPath &lt;clipPath&gt;
 *
 * Defines a clipping path, which is used to clip the rendering of other elements using paths and
 * shapes. The clipping path is defined by the child elements of this element. Compared to
 * \ref xml_mask, which uses the luminance or alpha of its rendered content to determine
 * visibility, `<clipPath>` uses paths and shapes to define the clipping area.
 *
 * This element is not rendered directly, but is referenced by other elements using the `clip-path`
 * CSS property.
 *
 * - DOM object: SVGClipPathElement
 * - SVG2 spec: https://drafts.fxtf.org/css-masking-1/#ClipPathElement
 *
 * A `<clipPath>` defines a geometry-based clipping region: its child geometry determines what is
 * inside, rather than author-provided alpha or luminance values. The renderer may anti-alias the
 * clip boundary, so edge pixels can have partial coverage, but clip content cannot create the
 * graded transparency available from a mask. The clipping region itself is built from ordinary
 * SVG shapes (\ref xml_rect, \ref xml_circle, \ref xml_path, etc.) placed inside the `<clipPath>`;
 * their union forms the visible area.
 *
 * Declare a `<clipPath>` inside \ref xml_defs with an `id`, then apply it to any shape via the
 * CSS `clip-path: url(#id)` property. For soft-edged, opacity-based, or luminance-driven
 * masking - where pixels can be partially visible - use \ref xml_mask instead.
 *
 * ```xml
 * <defs>
 *  <clipPath id="myClipPath">
 *    <circle cx="100" cy="100" r="80"/>
 *    <rect x="100" y="100" width="80" height="80"/>
 *  </clipPath>
 * </defs>
 *
 * <rect x="0" y="0" width="200" height="200" fill="purple" clip-path="url(#myClipPath)"/>
 * ```
 *
 * \htmlonly
 * <svg width="200" height="200" xmlns="http://www.w3.org/2000/svg">
 *   <defs>
 *     <clipPath id="myClipPath">
 *       <circle cx="100" cy="100" r="80"/>
 *       <rect x="100" y="100" width="80" height="80"/>
 *     </clipPath>
 *   </defs>
 *
 *   <rect x="0" y="0" width="200" height="200" fill="purple" clip-path="url(#myClipPath)"/>
 * </svg>
 * \endhtmlonly
 *
 * | Attribute       | Default           | Description  |
 * | --------------: | :---------------: | :----------- |
 * | `clipPathUnits` | `userSpaceOnUse`  | Defines the coordinate system for the contents of the clipPath. Either `userSpaceOnUse` or `objectBoundingBox`. |
 * | `transform`     | (none)            | Transform applied to the contents of the clipPath. |
 */

/**
 * DOM object for a \ref xml_clipPath element.
 *
 * This element and its children are never rendered directly, but may be referenced by other
 * elements, via `clip-path`.
 */
class SVGClipPathElement : public SVGElement {
  friend class details::ElementFactory;

private:
  /// Create an SVGClipPathElement wrapper from an entity.
  explicit SVGClipPathElement(EntityHandle handle) : SVGElement(handle) {}

  /**
   * Internal constructor to create the element on an existing \ref Entity.
   *
   * @param handle Entity handle.
   */
  static SVGClipPathElement CreateOn(EntityHandle handle);

public:
  /// Element type.
  static constexpr ElementType Type = ElementType::ClipPath;
  /// XML tag name, \ref xml_clipPath.
  static constexpr std::string_view Tag{"clipPath"};

  /**
   * Create a new \ref xml_clipPath element.
   *
   * @param document Containing document.
   */
  static SVGClipPathElement Create(SVGDocument& document) {
    DocumentMutationBatch mutation = CreateElementMutationBatch(document);
    DocumentWriteAccess& access = mutation.access();
    SVGClipPathElement result = CreateOn(CreateEmptyEntity(access));
    return result;
  }

  /**
   * Get the value of the `"clipPathUnits"` attribute.
   *
   * @return The attribute value.
   */
  ClipPathUnits clipPathUnits() const;

  /**
   * Set the value of the `"clipPathUnits"` attribute.
   *
   * @param value The new attribute value.
   */
  void setClipPathUnits(ClipPathUnits value);

  /// Get the transform applied to the contents of the clip path, which maps them into the user
  /// space given by \ref clipPathUnits. The `transform-origin` offset is not included.
  Transform2d transform() const;

  /**
   * Get the authored `transform` attribute as a list of functions, so `rotate(30 10 10)` keeps
   * its angle and center. Unlike \ref transform, this does not include a CSS `transform`
   * declaration, which overrides the attribute without changing it.
   *
   * @return The functions in authored order. The list is empty if the attribute is absent, empty,
   *   or not a valid transform list, which includes the CSS-only values `none` and `var()`.
   *   The computed matrix can differ from an empty list: it keeps its value when an attribute edit
   *   is not valid.
   */
  std::vector<TransformFunction> transformList() const;

  /**
   * Set the `transform` attribute from a list of functions. An empty list sets an empty
   * attribute, which is the identity. A CSS `transform` declaration still overrides it.
   *
   * Like the other typed setters, this does not edit \ref SVGDocument::source.
   *
   * @param functions Functions in authored order, so the last one applies to the content first.
   * @return False, leaving the element unchanged, if an argument or the combined matrix is not
   *   finite.
   */
  bool setTransformList(const std::vector<TransformFunction>& functions);
};

}  // namespace donner::svg
