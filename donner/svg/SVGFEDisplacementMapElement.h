#pragma once
/// @file

#include "donner/svg/SVGFilterInputAttributes.h"
#include "donner/svg/core/ChannelSelector.h"

namespace donner::svg {

/**
 * @page xml_feDisplacementMap &lt;feDisplacementMap&gt;
 *
 * Uses the pixel values from a second input to spatially displace the first input image.
 *
 * - DOM object: SVGFEDisplacementMapElement
 * - SVG2 spec: https://www.w3.org/TR/filter-effects/#feDisplacementMapElement
 *
 * This element is defined within a \ref xml_filter element, and is combined with other filter
 * primitives to define a filter applied on the input image.
 *
 * Example usage:
 *
 * ```xml
 * <filter id="MyFilter">
 *   <feTurbulence type="turbulence" baseFrequency="0.05" result="noise" />
 *   <feDisplacementMap in="SourceGraphic" in2="noise" scale="20" />
 * </filter>
 * ```
 *
 * \htmlonly
 * <svg id="xml_feDisplacementMap_diagram" width="320" height="160" viewBox="0 0 320 160" style="background-color: white" font-family="sans-serif" font-size="12">
 *   <defs>
 *     <filter id="xml_feDisplacementMap_filter" x="-10%" y="-10%" width="120%" height="120%">
 *       <feTurbulence type="turbulence" baseFrequency="0.05" numOctaves="2" result="xml_feDisplacementMap_noise" />
 *       <feDisplacementMap in="SourceGraphic" in2="xml_feDisplacementMap_noise" scale="20" />
 *     </filter>
 *   </defs>
 *   <rect x="20" y="30" width="100" height="70" fill="#3498db" />
 *   <text x="20" y="120" fill="black">Source</text>
 *   <rect x="180" y="30" width="100" height="70" fill="#3498db" filter="url(#xml_feDisplacementMap_filter)" />
 *   <text x="180" y="120" fill="black">scale="20"</text>
 * </svg>
 * \endhtmlonly
 *
 * | Attribute    | Default | Description  |
 * | -----------: | :-----: | :----------- |
 * | `scale`      | `0`     | Displacement scale factor in user units; normalized channel values map to offsets from `-scale/2` through `+scale/2`. |
 * | `xChannelSelector` | `A` | Channel (`R`, `G`, `B`, `A`) of `in2` used for x displacement. |
 * | `yChannelSelector` | `A` | Channel (`R`, `G`, `B`, `A`) of `in2` used for y displacement. |
 *
 * Inherits standard filter primitive attributes (`in`, `in2`, `result`, `x`, `y`, `width`,
 * `height`) from \ref donner::svg::SVGFilterPrimitiveStandardAttributes.
 */

/**
 * DOM object for a \ref xml_feDisplacementMap element.
 *
 * Spatially displaces pixels from the first input using channel values from the second input
 * as a displacement map. `scale` is the full displacement range, not the maximum magnitude: a
 * normalized channel value of `0` offsets by `-scale/2`, while `1` offsets by `+scale/2`. The
 * displacement at each pixel is: `dst[x,y] = src[x + scale*(map[x,y].xChannel - 0.5), y +
 * scale*(map[x,y].yChannel - 0.5)]`.
 */
class SVGFEDisplacementMapElement : public SVGFilterTwoInputs {
  friend class details::ElementFactory;

protected:
  /// Create an SVGFEDisplacementMapElement wrapper from an entity.
  explicit SVGFEDisplacementMapElement(EntityHandle handle) : SVGFilterTwoInputs(handle) {}

  /**
   * Internal constructor to create the element on an existing \ref Entity.
   *
   * @param handle Entity handle.
   */
  static SVGFEDisplacementMapElement CreateOn(EntityHandle handle);

public:
  /// Element type.
  static constexpr ElementType Type = ElementType::FeDisplacementMap;
  /// XML tag name, \ref xml_feDisplacementMap.
  static constexpr std::string_view Tag{"feDisplacementMap"};

  /**
   * Get the displacement range, in the coordinate system of the filter's `primitiveUnits`, the
   * authored value of the `scale` attribute. Returns the initial value 0 if the attribute is
   * missing or is not a number.
   */
  double scale() const;

  /**
   * Set the displacement range, in the coordinate system of the filter's `primitiveUnits`. This
   * writes the `scale` attribute, and does not edit the document's source text. A NaN or infinite
   * value is ignored, since an attribute cannot represent it.
   *
   * @param value New value, which must be finite.
   */
  void setScale(double value);

  /**
   * Get the channel of the second input that displaces pixels along the X-axis, the authored value
   * of the `xChannelSelector` attribute. Returns the initial value, \ref ChannelSelector::A, if the
   * attribute is missing or is not one of the keywords.
   */
  ChannelSelector xChannelSelector() const;

  /**
   * Set the channel of the second input that displaces pixels along the X-axis. This writes the
   * `xChannelSelector` attribute, and does not edit the document's source text.
   *
   * @param value New value.
   */
  void setXChannelSelector(ChannelSelector value);

  /**
   * Get the channel of the second input that displaces pixels along the Y-axis, the authored value
   * of the `yChannelSelector` attribute. Returns the initial value, \ref ChannelSelector::A, if the
   * attribute is missing or is not one of the keywords.
   */
  ChannelSelector yChannelSelector() const;

  /**
   * Set the channel of the second input that displaces pixels along the Y-axis. This writes the
   * `yChannelSelector` attribute, and does not edit the document's source text.
   *
   * @param value New value.
   */
  void setYChannelSelector(ChannelSelector value);
};

}  // namespace donner::svg
