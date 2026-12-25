#pragma once
/// @file

#include <vector>

#include "donner/base/DomError.h"
#include "donner/base/Expected.h"
#include "donner/svg/SVGElement.h"
#include "donner/svg/core/TransferFunctionType.h"

namespace donner::svg {

/**
 * Base class of the elements that define the transfer function of one color channel in an \ref
 * xml_feComponentTransfer: \ref xml_feFuncR, \ref xml_feFuncG, \ref xml_feFuncB and \ref
 * xml_feFuncA.
 *
 * The getters return the authored values. The setters write the content attributes, and do not edit
 * the document's source text.
 *
 * @see https://www.w3.org/TR/filter-effects-1/#InterfaceSVGComponentTransferFunctionElement
 */
class SVGComponentTransferFunctionElement : public SVGElement {
protected:
  /**
   * Constructor for \ref SVGComponentTransferFunctionElement, which must be constructed from a
   * derived class.
   *
   * @param handle The handle to the underlying entity.
   */
  explicit SVGComponentTransferFunctionElement(EntityHandle handle) : SVGElement(handle) {}

public:
  /// Returns true if the given element type can be cast to \ref
  /// SVGComponentTransferFunctionElement.
  static constexpr bool IsBaseOf(ElementType type) {
    return type == ElementType::FeFuncR || type == ElementType::FeFuncG ||
           type == ElementType::FeFuncB || type == ElementType::FeFuncA;
  }

  /**
   * Get the kind of transfer function, from the `type` attribute. Returns the initial value, \ref
   * TransferFunctionType::Identity, if the attribute is missing or is not one of the keywords.
   */
  TransferFunctionType functionType() const;

  /**
   * Set the kind of transfer function, which determines the attributes that have an effect.
   *
   * @param value Kind of transfer function.
   */
  void setFunctionType(TransferFunctionType value);

  /**
   * Get the lookup table for \ref TransferFunctionType::Table and \ref
   * TransferFunctionType::Discrete, from the `tableValues` attribute. The table is empty, which
   * leaves the channel unchanged, if the attribute is missing or has an item that is not a number.
   *
   * A value that alone exceeds the document's limit for parsed values, \ref
   * parser::SVGParser::Options::maximumParsedPayloadSize, is not parsed. By default that is about 1
   * MiB of text. \ref getAttribute still returns the text.
   *
   * @return The numbers. `OperationError` if the value exceeds the document's limit, never a
   *   shortened list.
   */
  [[nodiscard]] Expected<std::vector<double>, DomError> tableValues() const;

  /**
   * Set the lookup table for \ref TransferFunctionType::Table and \ref
   * TransferFunctionType::Discrete.
   *
   * @param values Values of the table.
   * @return `TypeError` if a number is NaN or infinite, since an attribute cannot represent it, or
   *   `OperationError` if the written value exceeds the document's limit, see \ref tableValues. The
   *   attribute is then unchanged.
   */
  Expected<void, DomError> setTableValues(const std::vector<double>& values);

  /**
   * Get the slope of the function for \ref TransferFunctionType::Linear, from the `slope`
   * attribute. Returns the initial value 1 if the attribute is missing or is not a number.
   */
  double slope() const;

  /**
   * Set the slope of the function for \ref TransferFunctionType::Linear. A NaN or infinite value is
   * ignored, since an attribute cannot represent it.
   *
   * @param value Slope, which must be finite.
   */
  void setSlope(double value);

  /**
   * Get the intercept of the function for \ref TransferFunctionType::Linear, from the `intercept`
   * attribute. Returns the initial value 0 if the attribute is missing or is not a number.
   */
  double intercept() const;

  /**
   * Set the intercept of the function for \ref TransferFunctionType::Linear. A NaN or infinite
   * value is ignored, since an attribute cannot represent it.
   *
   * @param value Intercept, which must be finite.
   */
  void setIntercept(double value);

  /**
   * Get the amplitude of the function for \ref TransferFunctionType::Gamma, from the `amplitude`
   * attribute. Returns the initial value 1 if the attribute is missing or is not a number.
   */
  double amplitude() const;

  /**
   * Set the amplitude of the function for \ref TransferFunctionType::Gamma. A NaN or infinite value
   * is ignored, since an attribute cannot represent it.
   *
   * @param value Amplitude, which must be finite.
   */
  void setAmplitude(double value);

  /**
   * Get the exponent of the function for \ref TransferFunctionType::Gamma, from the `exponent`
   * attribute. Returns the initial value 1 if the attribute is missing or is not a number.
   */
  double exponent() const;

  /**
   * Set the exponent of the function for \ref TransferFunctionType::Gamma. A NaN or infinite value
   * is ignored, since an attribute cannot represent it.
   *
   * @param value Exponent, which must be finite.
   */
  void setExponent(double value);

  /**
   * Get the offset of the function for \ref TransferFunctionType::Gamma, from the `offset`
   * attribute. Returns the initial value 0 if the attribute is missing or is not a number.
   */
  double offset() const;

  /**
   * Set the offset of the function for \ref TransferFunctionType::Gamma. A NaN or infinite value is
   * ignored, since an attribute cannot represent it.
   *
   * @param value Offset, which must be finite.
   */
  void setOffset(double value);
};

}  // namespace donner::svg
