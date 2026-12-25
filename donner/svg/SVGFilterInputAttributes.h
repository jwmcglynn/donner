#pragma once
/// @file

#include <optional>

#include "donner/base/RcString.h"
#include "donner/base/RcStringOrRef.h"
#include "donner/svg/SVGElement.h"
#include "donner/svg/SVGFilterPrimitiveStandardAttributes.h"

namespace donner::svg {

/**
 * Adds the `in` attribute to a filter element that reads an input image, on top of \p Base.
 *
 * Elements derive from this instead of \p Base: filter primitives use \ref
 * SVGFilterPrimitiveStandardAttributes as the base, and \ref xml_feMergeNode, which has no
 * subregion or result of its own, uses \ref SVGElement.
 *
 * @tparam Base Base class of the element, either \ref SVGFilterPrimitiveStandardAttributes or \ref
 * SVGElement.
 * @see https://www.w3.org/TR/filter-effects-1/#element-attrdef-filter-primitive-in
 */
template <typename Base>
class SVGFilterInput : public Base {
protected:
  /// Constructor to be called by derived classes. \ref SVGFilterInput cannot be instantiated
  /// directly.
  explicit SVGFilterInput(EntityHandle handle) : Base(handle) {}

public:
  /**
   * Get the input image of this element, the authored value of the `in` attribute. This is one of
   * the keywords `SourceGraphic`, `SourceAlpha`, `BackgroundImage`, `BackgroundAlpha`, `FillPaint`
   * and `StrokePaint`, or the \ref SVGFilterPrimitiveStandardAttributes::result "result" name of an
   * earlier primitive in the same filter.
   *
   * Returns \c std::nullopt if the attribute is missing or empty. The input is then the result of
   * the previous primitive, or `SourceGraphic` for the first primitive in the filter.
   */
  std::optional<RcString> in1() const;

  /**
   * Set the input image of this element. This writes the `in` attribute, and does not edit the
   * document's source text.
   *
   * @param value One of the input keywords or the result name of an earlier primitive, see \ref
   * in1. A name that no earlier primitive provides behaves as if the input was not set. Pass \c
   * std::nullopt to remove the attribute.
   */
  void setIn1(const std::optional<RcStringOrRef>& value);
};

extern template class SVGFilterInput<SVGElement>;
extern template class SVGFilterInput<SVGFilterPrimitiveStandardAttributes>;

/**
 * Base class of the filter primitives that combine two input images, which have both the `in` and
 * `in2` attributes: \ref xml_feBlend, \ref xml_feComposite and \ref xml_feDisplacementMap.
 */
class SVGFilterTwoInputs : public SVGFilterInput<SVGFilterPrimitiveStandardAttributes> {
protected:
  /// Constructor to be called by derived classes. \ref SVGFilterTwoInputs cannot be instantiated
  /// directly.
  explicit SVGFilterTwoInputs(EntityHandle handle) : SVGFilterInput(handle) {}

public:
  /**
   * Get the second input image of this primitive, the authored value of the `in2` attribute. Takes
   * the same values as \ref in1, and \c std::nullopt has the same meaning.
   */
  std::optional<RcString> in2() const;

  /**
   * Set the second input image of this primitive. This writes the `in2` attribute, and does not
   * edit the document's source text.
   *
   * @param value One of the input keywords or the result name of an earlier primitive, see \ref
   * in1. Pass \c std::nullopt to remove the attribute.
   */
  void setIn2(const std::optional<RcStringOrRef>& value);
};

/**
 * Base class of the filter primitives that sample their input on a pixel grid, which have the
 * `kernelUnitLength` attribute: \ref xml_feConvolveMatrix, \ref xml_feDiffuseLighting and \ref
 * xml_feSpecularLighting.
 *
 * Donner stores the attribute, but always renders with a grid of one device pixel. Filter Effects
 * deprecates the attribute.
 */
class SVGFilterKernelInput : public SVGFilterInput<SVGFilterPrimitiveStandardAttributes> {
protected:
  /// Constructor to be called by derived classes. \ref SVGFilterKernelInput cannot be instantiated
  /// directly.
  explicit SVGFilterKernelInput(EntityHandle handle) : SVGFilterInput(handle) {}

public:
  /**
   * Get the horizontal distance between the columns of the grid, the first number in the authored
   * value of the `kernelUnitLength` attribute.
   *
   * Returns \c std::nullopt, which is one device pixel, if the attribute is missing or is invalid.
   * Both numbers must be above 0.
   */
  std::optional<double> kernelUnitLengthX() const;

  /**
   * Get the vertical distance between the rows of the grid, the second number in the authored value
   * of the `kernelUnitLength` attribute. This is the same as \ref kernelUnitLengthX if there is
   * only one number.
   */
  std::optional<double> kernelUnitLengthY() const;

  /**
   * Set the distance between the columns and the rows of the grid. This writes the
   * `kernelUnitLength` attribute, and does not edit the document's source text. The call is ignored
   * if a value is NaN or infinite, since an attribute cannot represent it.
   *
   * @param valueX Horizontal distance in the units of the filter's `primitiveUnits`, above 0.
   * @param valueY Vertical distance in the same units, above 0.
   */
  void setKernelUnitLength(double valueX, double valueY);
};

}  // namespace donner::svg
