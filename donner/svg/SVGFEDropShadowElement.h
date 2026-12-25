#pragma once
/// @file

#include "donner/svg/SVGFilterInputAttributes.h"

namespace donner::svg {

/**
 * @page xml_feDropShadow &lt;feDropShadow&gt;
 *
 * Defines a filter primitive that creates a drop shadow effect.
 *
 * - DOM object: SVGFEDropShadowElement
 * - SVG2 spec: https://www.w3.org/TR/filter-effects/#feDropShadowElement
 *
 * Equivalent to: feGaussianBlur of the alpha channel of `in`, offset by dx/dy, flooded with
 * flood-color/flood-opacity, then merged under `in`.
 *
 * Example usage:
 *
 * ```xml
 * <filter id="shadow">
 *   <feDropShadow dx="3" dy="3" stdDeviation="2" flood-color="black" flood-opacity="0.5" />
 * </filter>
 * ```
 *
 * \htmlonly
 * <svg id="xml_feDropShadow_diagram" width="320" height="160" viewBox="0 0 320 160" style="background-color: white" font-family="sans-serif" font-size="12">
 *   <defs>
 *     <filter id="xml_feDropShadow_filter" x="-20%" y="-20%" width="140%" height="140%">
 *       <feDropShadow dx="4" dy="4" stdDeviation="3" flood-color="black" flood-opacity="0.5" />
 *     </filter>
 *   </defs>
 *   <rect x="30" y="30" width="70" height="70" fill="#4a90e2" />
 *   <text x="30" y="120" fill="black">Source</text>
 *   <rect x="190" y="30" width="70" height="70" fill="#4a90e2" filter="url(#xml_feDropShadow_filter)" />
 *   <text x="170" y="120" fill="black">dx=4 dy=4 stdDev=3</text>
 * </svg>
 * \endhtmlonly
 *
 * | Attribute       | Default | Description  |
 * | --------------: | :-----: | :----------- |
 * | `dx`            | `2`     | Horizontal offset of the shadow. |
 * | `dy`            | `2`     | Vertical offset of the shadow. |
 * | `stdDeviation`  | `2`     | Gaussian blur std. deviation applied to the shadow. |
 * | `flood-color`   | `black` | Shadow color (CSS property). |
 * | `flood-opacity` | `1`     | Shadow opacity (CSS property). |
 *
 * Inherits standard filter primitive attributes (`in`, `result`, `x`, `y`, `width`, `height`)
 * from \ref donner::svg::SVGFilterPrimitiveStandardAttributes.
 */

/**
 * DOM object for a \ref xml_feDropShadow element.
 */
class SVGFEDropShadowElement : public SVGFilterInput<SVGFilterPrimitiveStandardAttributes> {
  friend class details::ElementFactory;

protected:
  /// Create an SVGFEDropShadowElement wrapper from an entity.
  explicit SVGFEDropShadowElement(EntityHandle handle) : SVGFilterInput(handle) {}

  /// Internal constructor to create the element on an existing \ref donner::Entity.
  static SVGFEDropShadowElement CreateOn(EntityHandle handle);

public:
  /// Element type.
  static constexpr ElementType Type = ElementType::FeDropShadow;
  /// XML tag name, \ref xml_feDropShadow.
  static constexpr std::string_view Tag{"feDropShadow"};

  /**
   * Get the horizontal offset of the shadow, the authored value of the `dx` attribute. Returns the
   * initial value 2 if the attribute is missing or is not a number.
   */
  double dx() const;

  /**
   * Get the vertical offset of the shadow, the authored value of the `dy` attribute. Returns the
   * initial value 2 if the attribute is missing or is not a number.
   */
  double dy() const;

  /**
   * Set the horizontal offset of the shadow. This writes the `dx` attribute, and does not edit the
   * document's source text. A NaN or infinite value is ignored, since an attribute cannot represent
   * it.
   *
   * @param value Offset, which must be finite.
   */
  void setDx(double value);

  /**
   * Set the vertical offset of the shadow, see \ref setDx.
   *
   * @param value Offset, which must be finite.
   */
  void setDy(double value);

  /**
   * Get the standard deviation of the blur along the X-axis, the first number in the authored value
   * of the `stdDeviation` attribute. Returns the initial value 2 if the attribute is missing or
   * does not start with a number.
   */
  double stdDeviationX() const;

  /**
   * Get the standard deviation of the blur along the Y-axis, the second number in the authored
   * value of the `stdDeviation` attribute. This is the same as \ref stdDeviationX if there is no
   * valid second number.
   */
  double stdDeviationY() const;

  /**
   * Set the standard deviation of the blur. This writes the `stdDeviation` attribute, and does not
   * edit the document's source text. The call is ignored if a value is NaN or infinite, since an
   * attribute cannot represent it.
   *
   * @param valueX Standard deviation along the X-axis, which must be finite.
   * @param valueY Standard deviation along the Y-axis, which must be finite.
   */
  void setStdDeviation(double valueX, double valueY);
};

}  // namespace donner::svg
