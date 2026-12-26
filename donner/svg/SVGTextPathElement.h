#pragma once
/// @file

#include "donner/base/Length.h"
#include "donner/svg/SVGGraphicsElement.h"
#include "donner/svg/SVGTextContentElement.h"
#include "donner/svg/SVGTextPositioningElement.h"
#include "donner/svg/core/TextPath.h"

namespace donner::svg {

/**
 * @page xml_textPath &lt;textPath&gt;
 *
 * The `<textPath>` element renders text along an arbitrary path, given either inline with the
 * SVG 2 `path` attribute or by reference with `href`. It must be a child of a \ref xml_text
 * element.
 *
 * - DOM object: SVGTextPathElement
 * - SVG2 spec: https://www.w3.org/TR/SVG2/text.html#TextPathElement
 *
 * A `<textPath>` lets text flow along the curve of any \ref xml_path instead of in a straight
 * horizontal line - think of a label hugging the edge of a circle, a headline bent along a
 * wave, or caption text tracking the outline of a shape. Write the geometry directly in the
 * `path` attribute, or reference a shape by its `id` with `href`, and SVG lays out each glyph
 * along that geometry, automatically rotating it to follow the local tangent. The `startOffset`
 * attribute controls where along the path the text begins, allowing fine adjustment or
 * animation.
 *
 * `<textPath>` must always live inside a \ref xml_text element; it cannot be used on its own.
 *
 * \htmlonly
 * <svg id="xml_textPath" width="320" height="160" viewBox="0 0 320 160" style="background-color: white">
 *   <defs>
 *     <path id="xml_textPath_path" d="M 20 110 Q 160 -10 300 110" fill="none" />
 *   </defs>
 *   <use href="#xml_textPath_path" fill="none" stroke="#bbb" stroke-width="1" stroke-dasharray="4,3" />
 *   <text font-family="sans-serif" font-size="22" fill="#1f5a8a">
 *     <textPath href="#xml_textPath_path">Text flows along the path</textPath>
 *   </text>
 * </svg>
 * \endhtmlonly
 *
 * ```xml
 * <defs>
 *   <path id="myPath" d="M 20 110 Q 160 -10 300 110" fill="none"/>
 * </defs>
 * <text font-size="22">
 *   <textPath href="#myPath">Text flows along the path</textPath>
 * </text>
 * ```
 *
 * | Attribute     | Default   | Description                                              |
 * | ------------: | :-------: | :------------------------------------------------------- |
 * | `path`        | (none)    | Path data laid out in this element's own user space. Takes precedence over `href`. |
 * | `href`        | (none)    | Reference to a `<path>` or any basic shape, whose equivalent path is used. Supplies the geometry when `path` is absent or yields none. |
 * | `startOffset` | `0`       | Offset along the path where text begins                  |
 * | `method`      | `align`   | `align` places each glyph rigidly on the tangent. `stretch` warps outline points along path normals. |
 * | `side`        | `left`    | `left` or `right`. `right` places text on the other side by reversing the direction of travel. |
 * | `spacing`     | `exact`   | `exact` advances glyphs by their shaped widths. `auto` leaves the choice to the user agent, and Donner chooses the same spacing as `exact`. |
 *
 * \note The parser accepts `x`, `y`, `dx`, `dy`, and `rotate` on `<textPath>` for DOM fidelity,
 *       but text layout intentionally ignores those attributes on the `<textPath>` element itself,
 *       matching the SVG text model. Apply positioning to the parent \ref xml_text or nested
 *       \ref xml_tspan content instead.
 *
 */

/**
 * DOM object for a \ref xml_textPath element.
 *
 * The `<textPath>` element places text along an arbitrary SVG path, allowing text to follow
 * curves and complex shapes. The geometry comes from the SVG 2 `path` attribute when it parses
 * to at least one subpath, and otherwise from the `href` attribute, which may name a `<path>` or
 * any basic shape. `startOffset` positions the text along that geometry, and `side="right"`
 * places it on the other side by reversing the direction of travel. `spacing="auto"` leaves the
 * inter-glyph spacing to the user agent, and Donner chooses the same spacing as `exact`.
 * `method="stretch"` warps glyph outline endpoints and control points along perpendiculars to the
 * path.
 *
 * \see https://www.w3.org/TR/SVG2/text.html#TextPathElement
 */
class SVGTextPathElement : public SVGTextPositioningElement {
  friend class details::ElementFactory;

private:
  /// Create an SVGTextPathElement wrapper from an entity.
  explicit SVGTextPathElement(EntityHandle handle) : SVGTextPositioningElement(handle) {}

  /**
   * Internal constructor to create the element on an existing \ref Entity.
   *
   * @param handle Entity handle.
   */
  static SVGTextPathElement CreateOn(EntityHandle handle);

public:
  /// Element type.
  static constexpr ElementType Type = ElementType::TextPath;
  /// XML tag name, \ref xml_textPath.
  static constexpr std::string_view Tag{"textPath"};

  static_assert(SVGTextPositioningElement::IsBaseOf(Type));
  static_assert(SVGTextContentElement::IsBaseOf(Type));
  static_assert(SVGGraphicsElement::IsBaseOf(Type));

  /**
   * Create a new \ref xml_textPath element within the specified document.
   *
   * @param document Containing document.
   */
  static SVGTextPathElement Create(SVGDocument& document) {
    DocumentMutationBatch mutation = CreateElementMutationBatch(document);
    DocumentWriteAccess& access = mutation.access();
    SVGTextPathElement result = CreateOn(CreateEmptyEntity(access));
    return result;
  }

  /**
   * Set the `href` attribute, which references the shape supplying the path geometry. It is used
   * only when the `path` attribute is absent or parses to no subpath.
   *
   * @param href IRI reference (e.g., "#myPath").
   */
  void setHref(const RcStringOrRef& href);

  /**
   * Get the authored value of the `href` attribute, if specified, which an animation does not
   * change.
   */
  std::optional<RcString> href() const;

  /**
   * Set the `startOffset` attribute.
   *
   * @param offset Offset along the path where text begins.
   */
  void setStartOffset(std::optional<Lengthd> offset);

  /**
   * Get the `startOffset` attribute value.
   */
  std::optional<Lengthd> startOffset() const;

  /**
   * Set the `method` attribute, which selects how glyphs are placed along the path. This writes the
   * `method` attribute, and does not edit the document's source text.
   *
   * @param method Glyph placement method.
   */
  void setMethod(TextPathMethod method);

  /**
   * Get the authored value of the `method` attribute, which an animation does not change. Returns
   * the initial value, \ref TextPathMethod::Align, if the attribute is missing or is not one of its
   * keywords.
   */
  TextPathMethod method() const;

  /**
   * Set the `spacing` attribute, which controls the spacing between glyphs. Both values currently
   * produce the same layout. This writes the `spacing` attribute, and does not edit the document's
   * source text.
   *
   * @param spacing Glyph spacing mode.
   */
  void setSpacing(TextPathSpacing spacing);

  /**
   * Get the authored value of the `spacing` attribute, which an animation does not change. Returns
   * the initial value, \ref TextPathSpacing::Exact, if the attribute is missing or is not one of
   * its keywords.
   */
  TextPathSpacing spacing() const;

  /**
   * Set the `side` attribute, which selects the side of the path text is placed on. This writes the
   * `side` attribute, and does not edit the document's source text.
   *
   * @param side Side of the path.
   */
  void setSide(TextPathSide side);

  /**
   * Get the authored value of the `side` attribute, which an animation does not change. Returns the
   * initial value, \ref TextPathSide::Left, if the attribute is missing or is not one of its
   * keywords.
   */
  TextPathSide side() const;

private:
  /// Invalidate cached data from the render or layout tree.
  void invalidate() const;

  /// Recompute any text layout or bounding box if needed.
  void compute() const;
};

}  // namespace donner::svg
