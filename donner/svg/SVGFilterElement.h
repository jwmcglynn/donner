#pragma once
/// @file

#include "donner/base/Length.h"
#include "donner/base/OptionalRef.h"
#include "donner/base/RcStringOrRef.h"
#include "donner/svg/SVGElement.h"
#include "donner/svg/components/filter/FilterUnits.h"

namespace donner::svg {

/**
 * @page xml_filter &lt;filter&gt;
 *
 * Defines filter effects which can be applied to graphical elements.
 *
 * - DOM object: SVGFilterElement
 * - SVG2 spec: https://www.w3.org/TR/filter-effects/#FilterElement
 *
 * These elements are typically placed within a `<defs>` element, and then referenced by id from a
 * `filter` attribute.
 *
 * Inside the `<filter>` element there may be any number of filter primitive elements, such as
 * `<feGaussianBlur>`.
 *
 * Example usage:
 *
 * ```xml
 * <filter id="MyFilter">
 *   <feGaussianBlur in="SourceGraphic" stdDeviation="5" />
 * </filter>
 * ```
 *
 * To reference it with the filter attribute:
 * ```xml
 * <rect filter="url(#MyFilter)" width="300" height="300" />
 * ```
 *
 * \htmlonly
 * <svg id="xml_filter_diagram" width="400" height="220" viewBox="0 0 400 220" style="background-color: white" font-family="sans-serif" font-size="12">
 *   <defs>
 *     <filter id="xml_filter_userSpace" filterUnits="userSpaceOnUse" x="40" y="50" width="120" height="90">
 *       <feGaussianBlur in="SourceGraphic" stdDeviation="3" />
 *     </filter>
 *     <filter id="xml_filter_objBBox" filterUnits="objectBoundingBox" x="-10%" y="-10%" width="120%" height="120%">
 *       <feGaussianBlur in="SourceGraphic" stdDeviation="3" />
 *     </filter>
 *   </defs>
 *   <text x="10" y="22" fill="#555" font-weight="bold">&lt;filter&gt; region (dashed)</text>
 *   <rect x="40" y="50" width="120" height="90" fill="none" stroke="gray" stroke-dasharray="4,3" />
 *   <rect x="55" y="68" width="90" height="55" fill="#4a90e2" filter="url(#xml_filter_userSpace)" />
 *   <text x="100" y="165" text-anchor="middle" fill="#333" font-weight="bold">filterUnits =</text>
 *   <text x="100" y="182" text-anchor="middle" fill="#333" font-family="monospace">"userSpaceOnUse"</text>
 *   <rect x="240" y="50" width="120" height="90" fill="none" stroke="gray" stroke-dasharray="4,3" />
 *   <rect x="255" y="68" width="90" height="55" fill="#e27a4a" filter="url(#xml_filter_objBBox)" />
 *   <text x="300" y="165" text-anchor="middle" fill="#333" font-weight="bold">filterUnits =</text>
 *   <text x="300" y="182" text-anchor="middle" fill="#333" font-family="monospace">"objectBoundingBox"</text>
 * </svg>
 * \endhtmlonly
 *
 * | Attribute        | Default              | Description  |
 * | ---------------: | :------------------: | :----------- |
 * | `filterUnits`    | `objectBoundingBox`  | Coordinate system for `x`, `y`, `width`, `height`. |
 * | `primitiveUnits` | `userSpaceOnUse`     | Coordinate system for child filter primitives. |
 * | `x`              | `-10%`               | X position of the filter region. |
 * | `y`              | `-10%`               | Y position of the filter region. |
 * | `width`          | `120%`               | Width of the filter region. |
 * | `height`         | `120%`               | Height of the filter region. |
 * | `href`           | (none)               | Reference to another `<filter>` whose attributes and primitive children may be inherited. |
 *
 * ## Template inheritance
 *
 * `href` can reference another `<filter>` as a template. Unspecified region and units attributes
 * are inherited along the reference chain, with values on the referencing filter taking
 * precedence. Filter primitive children are not merged: Donner uses the first filter in the chain
 * that contains primitive children. A missing target, a target that is not a `<filter>`, or a
 * circular reference emits a parse warning and stops inheritance at that point; any valid prefix
 * of the chain is still used.
 */

/**
 * DOM object for a \ref xml_filter element.
 *
 * ```xml
 * <filter id="MyFilter">
 *   <feGaussianBlur in="SourceGraphic" stdDeviation="5" />
 * </filter>
 * ```
 *
 * To reference it with a filter:
 * ```xml
 * <rect filter="url(#MyFilter)" width="300" height="300" />
 * ```
 */
class SVGFilterElement : public SVGElement {
  friend class details::ElementFactory;

protected:
  /// Create an SVGFilterElement wrapper from an entity.
  explicit SVGFilterElement(EntityHandle handle) : SVGElement(handle) {}

  /**
   * Internal constructor to create the element on an existing \ref Entity.
   *
   * @param handle Entity handle.
   */
  static SVGFilterElement CreateOn(EntityHandle handle);

public:
  /// Element type.
  static constexpr ElementType Type = ElementType::Filter;
  /// XML tag name, \ref xml_filter.
  static constexpr std::string_view Tag{"filter"};

  /**
   * Create a new \ref xml_filter element.
   *
   * @param document Containing document.
   */
  static SVGFilterElement Create(SVGDocument& document) {
    DocumentMutationBatch mutation = CreateElementMutationBatch(document);
    DocumentWriteAccess& access = mutation.access();
    SVGFilterElement result = CreateOn(CreateEmptyEntity(access));
    return result;
  }

  /**
   * Get the top-left X coordinate of the filter region, which defines a rectangular region on the
   * canvas to which this filter applies. The initial value is '-10%'.
   */
  Lengthd x() const;

  /**
   * Get the top-left Y coordinate of the filter region, which defines a rectangular region on the
   * canvas to which this filter applies. The initial value is '-10%'.
   */
  Lengthd y() const;

  /**
   * Get the width of the filter region, which defines a rectangular region on the
   * canvas to which this filter applies. The initial value is '120%'.
   */
  Lengthd width() const;

  /**
   * Get the height of the filter region, which defines a rectangular region on the
   * canvas to which this filter applies. The initial value is '120%'.
   */
  Lengthd height() const;

  /**
   * Get the authored value of the `href` attribute, if specified, which an animation does not
   * change. It references another filter element whose attributes and primitive children may be
   * inherited.
   */
  std::optional<RcString> href() const;

  /**
   * Set the top-left X coordinate of the filter region, which defines a rectangular region on the
   * canvas to which this filter applies. The initial value is '-10%'.
   *
   * @param value Coordinate value.
   */
  void setX(const Lengthd& value);

  /**
   * Set the top-left Y coordinate of the filter region, which defines a rectangular region on the
   * canvas to which this filter applies. The initial value is '-10%'.
   *
   * @param value Coordinate value.
   */
  void setY(const Lengthd& value);

  /**
   * Set the width of the filter region, which defines a rectangular region on the
   * canvas to which this filter applies. The initial value is '120%'.
   *
   * @param value Dimension value.
   */
  void setWidth(const Lengthd& value);

  /**
   * Set the height of the filter region, which defines a rectangular region on the
   * canvas to which this filter applies. The initial value is '120%'.
   *
   * @param value Dimension value.
   */
  void setHeight(const Lengthd& value);

  /**
   * Set the `href` attribute, which references another filter element whose attributes and
   * primitive children may be inherited.
   *
   * @param value The href value to set.
   */
  void setHref(OptionalRef<RcStringOrRef> value);

  /**
   * Get the `filterUnits` attribute which defines the coordinate system for attributes `x`,
   * `y`, `width`, `height`.
   *
   * The default is \ref FilterUnits::ObjectBoundingBox, where (0, 0) is the top-left corner of the
   * element that references the filter, and (1, 1) is the bottom-right corner.
   */
  FilterUnits filterUnits() const;

  /**
   * Set the `filterUnits` attribute which defines the coordinate system for attributes `x`,
   * `y`, `width`, `height`.
   *
   * \see \ref filterUnits()
   *
   * @param value The coordinate system for attributes `x`, `y`, `width`, `height`.
   */
  void setFilterUnits(FilterUnits value);

  /**
   * Get the `primitiveUnits` attribute which defines the coordinate system for the various
   * length values within the filter primitives and for the attributes that define the filter
   * primitive subregion.
   *
   * The default is \ref PrimitiveUnits::UserSpaceOnUse, where the user coordinate system in place
   * at the time when the `filter` element is referenced is used.
   */
  PrimitiveUnits primitiveUnits() const;

  /**
   * Set the `primitiveUnits` attribute which defines the coordinate system for the various
   * length values within the filter primitives and for the attributes that define the filter
   * primitive subregion.
   *
   * \see \ref primitiveUnits()
   *
   * @param value The coordinate system for the various length values within the filter primitives.
   */
  void setPrimitiveUnits(PrimitiveUnits value);
};

}  // namespace donner::svg
