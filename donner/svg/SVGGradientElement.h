#pragma once
/// @file

#include <vector>

#include "donner/base/Transform.h"
#include "donner/svg/SVGElement.h"
#include "donner/svg/core/Gradient.h"
#include "donner/svg/core/TransformFunction.h"

namespace donner::svg {

/**
 * Base class for SVG gradient elements, such as \ref SVGLinearGradientElement and \ref
 * SVGRadialGradientElement.
 *
 * This stores common attributes for gradients, such as `gradientUnits` and `spreadMethod`, and also
 * supports inheriting attributes from other gradients with the `href` attribute.
 *
 * \see https://www.w3.org/TR/SVG2/pservers.html#InterfaceSVGGradientElement
 *
 * | Attribute | Default | Description |
 * | --------: | :-----: | :---------- |
 * | `gradientUnits` | `objectBoundingBox` | The coordinate system for the gradient, either `userSpaceOnUse` or `objectBoundingBox`. |
 * | `gradientTransform` | (none) | A transform to apply to the gradient. |
 * | `spreadMethod` | `pad` | How to handle colors outside the gradient. Either `pad`, `reflect`, or `repeat`. |
 * | `href`    | (none)  | A URL reference to a template gradient element, which is then used as a template for this gradient. Example: `<linearGradient id="MyGradient" href="#MyGradient2" />` |
 */
class SVGGradientElement : public SVGElement {
  friend class parser::SVGParserImpl;

protected:
  /**
   * Constructor for SVGGradientElement, which must be constructed from a derived class.
   *
   * @param handle The handle to the underlying entity.
   */
  explicit SVGGradientElement(EntityHandle handle);

  /// Invalidates cached gradient-derived state after a DOM mutation.
  void invalidate() const;

public:
  /// Returns true if the given element type can be cast to \ref SVGGradientElement.
  static constexpr bool IsBaseOf(ElementType type) {
    return type == ElementType::LinearGradient || type == ElementType::RadialGradient;
  }

  /**
   * `href` attribute to allow inheriting attributes from another gradient.
   *
   * ```xml
   * <linearGradient id="MyGradient" x1="0" y1="0" x2="1" y2="0">
   *   <stop offset="0%" stop-color="blue" />
   *   <stop offset="100%" stop-color="yellow" />
   * </linearGradient>
   *
   * <linearGradient id="MyGradient2" href="#MyGradient" gradientTransform="rotate(45)">
   *  <!-- Stops are inherited from MyGradient -->
   * </linearGradient>
   * ```
   *
   * \htmlonly
   * <svg height="300" width="620">
   *   <style>
   *     text { font-size: 16px; font-weight: bold; color: black; text-anchor: middle }
   *   </style>
   *   <linearGradient id="MyGradient" x1="0" y1="0" x2="1" y2="0">
   *     <stop offset="0%" stop-color="blue" />
   *     <stop offset="100%" stop-color="yellow" />
   *   </linearGradient>
   *   <linearGradient id="MyGradient2" href="#MyGradient" gradientTransform="rotate(45)">
   *     <!-- Stops are inherited from MyGradient -->
   *   </linearGradient>
   *   <rect fill="url(#MyGradient)" width="300" height="300" />
   *   <text x="150" y="280">Original</text>
   *   <rect fill="url(#MyGradient2)" x="320" width="300" height="300" />
   *   <text x="470" y="280">Inherited with rotate(45)</text>
   * </svg>
   * \endhtmlonly
   *
   * The attributes that can be inherited are:
   * - `gradientUnits`, `spreadMethod`, and `gradientTransform` (when unset on the referencing
   *   gradient).
   * - For \ref SVGLinearGradientElement, `x1`, `y1`, `x2`, and `y2`.
   * - For \ref SVGRadialGradientElement, `cx`, `cy`, `r`, `fx`, `fy`, and `fr`.
   * - \ref xml_stop child elements, if this element has none itself.
   *
   * \see https://www.w3.org/TR/SVG2/pservers.html#LinearGradientElementHrefAttribute
   * \see https://www.w3.org/TR/SVG2/pservers.html#RadialGradientElementHrefAttribute
   *
   * @returns The authored value of the `href` attribute, which an animation does not change: a URL
   *   reference to a template gradient element. To be valid, the reference must be to a different
   *   \ref xml_linearGradient or a \ref xml_radialGradient element.
   */
  std::optional<RcString> href() const;

  /**
   * `gradientUnits` attribute to specify the coordinate system for the gradient.
   *
   * The default is \ref GradientUnits::ObjectBoundingBox, where (0, 0) is the top-left corner of
   * the element that references the gradient, and (1, 1) is the bottom-right corner.
   *
   * This affects the following attributes:
   * - For \ref SVGLinearGradientElement, `x1`, `y1`, `x2`, and `y2`.
   * - For \ref SVGRadialGradientElement, `cx`, `cy`, `r`, `fx`, `fy`, and `fr`.
   */
  GradientUnits gradientUnits() const;

  /**
   * `gradientTransform` attribute to specify a transform to apply to the gradient.
   *
   * The default is the identity transform.
   */
  Transform2d gradientTransform() const;

  /**
   * The element's own transform as the renderer applies it: the `gradientTransform` attribute or a
   * CSS `transform`, pivoted about `transform-origin`, mapping gradient coordinates to the user
   * space of the painted element.
   *
   * @return The transform, or `std::nullopt` when the element authors none, in which case it
   *   inherits the transform of its `href` template.
   */
  std::optional<Transform2d> authoredGradientTransform() const;

  /**
   * `spreadMethod` attribute to specify how to fill the area outside the gradient.
   *
   * The default is \ref GradientSpreadMethod::Pad, which fills with the start or end color.
   *
   * \copydoc GradientSpreadMethod
   */
  GradientSpreadMethod spreadMethod() const;

  /**
   * `href` attribute to allow inheriting attributes from another gradient.
   *
   * \see \ref href()
   *
   * @param value URL reference such as `"#otherId"` to a template gradient element, or
   *   `std::nullopt` to remove the attribute. To be valid, the reference must be to a different
   *   \ref xml_linearGradient or a \ref xml_radialGradient element.
   */
  void setHref(const std::optional<RcString>& value);

  /**
   * `gradientUnits` attribute to specify the coordinate system for the gradient.
   *
   * \see \ref gradientUnits()
   *
   * @param value The coordinate system for the gradient.
   */
  void setGradientUnits(GradientUnits value);

  /**
   * `gradientTransform` attribute to specify a transform to apply to the gradient.
   *
   * \see \ref gradientTransform()
   *
   * @param value The transform to apply to the gradient.
   */
  void setGradientTransform(const Transform2d& value);

  /**
   * Get the authored `gradientTransform` attribute as a list of functions, so `rotate(30 10 10)`
   * keeps its angle and center. Unlike \ref gradientTransform, this does not include a CSS
   * `transform` declaration, which overrides the attribute without changing it. The list of an
   * `href` template is not included.
   *
   * @return The functions in authored order. The list is empty if the attribute is absent, empty,
   *   or not a valid transform list, which includes the CSS-only values `none` and `var()`.
   *   The computed matrix can differ from an empty list: it keeps its value when an attribute edit
   *   is not valid.
   *   A matrix set through \ref setGradientTransform is returned as one `matrix()` function until a
   *   new list is set, even if the attribute is written in between.
   */
  std::vector<TransformFunction> gradientTransformList() const;

  /**
   * Set the `gradientTransform` attribute from a list of functions. An empty list sets an empty
   * attribute, so the transform of an `href` template applies, as it does without the attribute.
   * To override the template with the identity, set a function such as `translate(0)`. A CSS
   * `transform` declaration still overrides the attribute.
   *
   * Like the other typed setters, this does not edit \ref SVGDocument::source.
   *
   * @param functions Functions in authored order, so the last one applies to the content first.
   * @return False, leaving the element unchanged, if an argument or the combined matrix is not
   *   finite.
   */
  bool setGradientTransformList(const std::vector<TransformFunction>& functions);

  /**
   * `spreadMethod` attribute to specify how to fill the area outside the gradient.
   *
   * \see \ref spreadMethod()
   *
   * @param value The method to use to fill the area outside the gradient.
   */
  void setSpreadMethod(GradientSpreadMethod value);
};

}  // namespace donner::svg
