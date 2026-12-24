#pragma once
/// @file

#include <optional>
#include <string_view>

#include "donner/base/Box.h"
#include "donner/base/OptionalRef.h"
#include "donner/svg/SVGElement.h"
#include "donner/svg/core/PreserveAspectRatio.h"

namespace donner::svg {

/**
 * @page xml_view &lt;view&gt;
 *
 * Defines a predefined view of the document: a `viewBox` and `preserveAspectRatio` that a
 * fragment identifier naming the view can apply in place of the root \ref xml_svg element's own
 * values. The `<view>` element itself is never rendered.
 *
 * - DOM object: SVGViewElement
 * - SVG2 spec: https://www.w3.org/TR/SVG2/linking.html#ViewElement
 *
 * A typical use is a sprite sheet, where each `<view>` names the region of one icon:
 *
 * ```xml
 * <svg viewBox="0 0 200 100" xmlns="http://www.w3.org/2000/svg">
 *   <view id="left" viewBox="0 0 100 100" />
 *   <view id="right" viewBox="100 0 100 100" />
 *   <circle cx="50" cy="50" r="40" fill="blue" />
 *   <rect x="110" y="10" width="80" height="80" fill="green" />
 * </svg>
 * ```
 *
 * An \ref xml_image that references a file with a fragment, such as `sprites.svg#left`, shows that
 * view of it, and \ref SVGDocument::setCurrentView selects a view of the document itself. The
 * `svgView()` and media fragment forms such as `#xywh=0,0,10,10` are not supported.
 *
 * | Attribute             | Default         | Description |
 * | ---------------------:| :-------------: | :---------- |
 * | `viewBox`             | (none)          | A list of four numbers (min-x, min-y, width, height) separated by whitespace and/or commas that specify the rectangle in user space this view shows. |
 * | `preserveAspectRatio` | `xMidYMid meet` | How the `viewBox` of this view is fitted to the viewport when the view is applied. A view without the attribute uses the value of the root. |
 */

/**
 * DOM object for a \ref xml_view element, which defines a predefined view of the document.
 *
 * The element is never rendered. It holds a `viewBox` and a `preserveAspectRatio`, matching the
 * SVG 2 `SVGViewElement` interface, which includes `SVGFitToViewBox`.
 */
class SVGViewElement : public SVGElement {
  friend class details::ElementFactory;

private:
  /// Create an SVGViewElement wrapper from an entity.
  explicit SVGViewElement(EntityHandle handle) : SVGElement(handle) {}

  /**
   * Internal constructor to create the element on an existing \ref Entity.
   *
   * @param handle Entity handle.
   */
  static SVGViewElement CreateOn(EntityHandle handle);

public:
  /// Element type.
  static constexpr ElementType Type = ElementType::View;
  /// XML tag name, \ref xml_view.
  static constexpr std::string_view Tag{"view"};

  /**
   * Create a new \ref xml_view element.
   *
   * @param document Containing document.
   */
  static SVGViewElement Create(SVGDocument& document) {
    DocumentMutationBatch mutation = CreateElementMutationBatch(document);
    DocumentWriteAccess& access = mutation.access();
    SVGViewElement result = CreateOn(CreateEmptyEntity(access));
    return result;
  }

  /**
   * Set the `viewBox` attribute, the rectangle in user space that this view shows.
   *
   * @param viewBox The viewBox value to set, or \c std::nullopt to clear it.
   */
  void setViewBox(OptionalRef<Box2d> viewBox);

  /**
   * Get the parsed value of the `viewBox` attribute, if specified.
   *
   * @return The viewBox rectangle, if set.
   */
  std::optional<Box2d> viewBox() const;

  /**
   * Set the `preserveAspectRatio` attribute, which determines how the view's `viewBox` is fitted
   * to the viewport when the view is applied.
   *
   * A view that specifies no value uses the one of the root \ref xml_svg. Any value set here, also
   * the default `xMidYMid meet`, overrides the root. To use the root's value again, set the
   * attribute and remove it.
   *
   * @param preserveAspectRatio The preserveAspectRatio value to set.
   */
  void setPreserveAspectRatio(PreserveAspectRatio preserveAspectRatio);

  /**
   * Get the value of the `preserveAspectRatio` attribute.
   *
   * @return The preserveAspectRatio setting, `xMidYMid meet` if not specified.
   */
  PreserveAspectRatio preserveAspectRatio() const;
};

}  // namespace donner::svg
