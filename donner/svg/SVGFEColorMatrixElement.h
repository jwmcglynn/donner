#pragma once
/// @file

#include <vector>

#include "donner/base/DomError.h"
#include "donner/base/Expected.h"
#include "donner/svg/SVGFilterInputAttributes.h"
#include "donner/svg/core/ColorMatrixType.h"

namespace donner::svg {

/**
 * @page xml_feColorMatrix &lt;feColorMatrix&gt;
 *
 * Defines a filter primitive that applies a matrix transformation on color values.
 *
 * - DOM object: SVGFEColorMatrixElement
 * - SVG2 spec: https://www.w3.org/TR/filter-effects/#feColorMatrixElement
 *
 * This element supports four modes: a direct 5x4 matrix, a saturation adjustment,
 * a hue rotation, and a luminance-to-alpha conversion.
 *
 * Example usage:
 *
 * ```xml
 * <filter id="Grayscale">
 *   <feColorMatrix type="saturate" values="0" />
 * </filter>
 * ```
 *
 * \htmlonly
 * <svg id="xml_feColorMatrix_diagram" width="320" height="200" viewBox="0 0 320 200" style="background-color: white" font-family="sans-serif" font-size="12">
 *   <defs>
 *     <linearGradient id="xml_feColorMatrix_grad" x1="0" y1="0" x2="1" y2="0">
 *       <stop offset="0%" stop-color="#e74c3c" />
 *       <stop offset="50%" stop-color="#f1c40f" />
 *       <stop offset="100%" stop-color="#2ecc71" />
 *     </linearGradient>
 *     <filter id="xml_feColorMatrix_gray" x="-5%" y="-5%" width="110%" height="110%">
 *       <feColorMatrix in="SourceGraphic" type="saturate" values="0" />
 *     </filter>
 *     <filter id="xml_feColorMatrix_hue" x="-5%" y="-5%" width="110%" height="110%">
 *       <feColorMatrix in="SourceGraphic" type="hueRotate" values="90" />
 *     </filter>
 *   </defs>
 *   <rect x="20" y="20" width="80" height="50" fill="url(#xml_feColorMatrix_grad)" />
 *   <text x="20" y="85" fill="black">Source</text>
 *   <rect x="120" y="20" width="80" height="50" fill="url(#xml_feColorMatrix_grad)" filter="url(#xml_feColorMatrix_gray)" />
 *   <text x="115" y="85" fill="black">saturate="0"</text>
 *   <rect x="220" y="20" width="80" height="50" fill="url(#xml_feColorMatrix_grad)" filter="url(#xml_feColorMatrix_hue)" />
 *   <text x="215" y="85" fill="black">hueRotate="90"</text>
 * </svg>
 * \endhtmlonly
 *
 * | Attribute | Default  | Description  |
 * | --------: | :------: | :----------- |
 * | `type`    | `matrix` | One of `matrix`, `saturate`, `hueRotate`, `luminanceToAlpha`. |
 * | `values`  | (none)   | Matrix values or scalar parameter depending on `type`. |
 *
 * Inherits standard filter primitive attributes (`in`, `result`, `x`, `y`, `width`, `height`)
 * from \ref donner::svg::SVGFilterPrimitiveStandardAttributes.
 */

/**
 * DOM object for a \ref xml_feColorMatrix element.
 *
 * Applies a matrix transformation to the RGBA color and alpha values of every pixel of the
 * input graphics to produce an output with a new set of color values.
 */
class SVGFEColorMatrixElement : public SVGFilterInput<SVGFilterPrimitiveStandardAttributes> {
  friend class details::ElementFactory;

protected:
  /// Create an SVGFEColorMatrixElement wrapper from an entity.
  explicit SVGFEColorMatrixElement(EntityHandle handle) : SVGFilterInput(handle) {}

  /// Internal constructor to create the element on an existing \ref donner::Entity.
  static SVGFEColorMatrixElement CreateOn(EntityHandle handle);

public:
  /// Element type.
  static constexpr ElementType Type = ElementType::FeColorMatrix;
  /// XML tag name, \ref xml_feColorMatrix.
  static constexpr std::string_view Tag{"feColorMatrix"};

  /**
   * Get the matrix operation, the authored value of the `type` attribute. Returns the initial
   * value, \ref ColorMatrixType::Matrix, if the attribute is missing or is not one of the keywords.
   */
  ColorMatrixType matrixType() const;

  /**
   * Set the matrix operation. This writes the `type` attribute, and does not edit the document's
   * source text.
   *
   * @param value Matrix operation, which determines the meaning of \ref values.
   */
  void setMatrixType(ColorMatrixType value);

  /**
   * Get the parameters of the matrix operation, the authored value of the `values` attribute. The
   * list ends before the first item that is not a number, and is empty if the attribute is missing.
   *
   * A missing attribute behaves as the identity matrix for \ref ColorMatrixType::Matrix, 1 for \ref
   * ColorMatrixType::Saturate and 0 for \ref ColorMatrixType::HueRotate.
   *
   * A value that alone exceeds the document's limit for parsed values, \ref
   * parser::SVGParser::Options::maximumParsedPayloadSize, is not parsed. By default that is about 1
   * MiB of text. \ref getAttribute still returns the text.
   *
   * @return The numbers. `OperationError` if the value exceeds the document's limit, never a
   *   shortened list.
   */
  [[nodiscard]] Expected<std::vector<double>, DomError> values() const;

  /**
   * Set the parameters of the matrix operation. This writes the `values` attribute, and does not
   * edit the document's source text.
   *
   * @param values 20 numbers in row order for \ref ColorMatrixType::Matrix, one number for \ref
   * ColorMatrixType::Saturate and \ref ColorMatrixType::HueRotate, and none for \ref
   * ColorMatrixType::LuminanceToAlpha.
   * @return `TypeError` if a number is NaN or infinite, since an attribute cannot represent it, or
   *   `OperationError` if the written value exceeds the document's limit, see \ref values. The
   *   attribute is then unchanged.
   */
  Expected<void, DomError> setValues(const std::vector<double>& values);
};

}  // namespace donner::svg
