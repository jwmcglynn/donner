#pragma once
/// @file

#include <optional>
#include <string_view>

#include "donner/base/Vector2.h"
#include "donner/svg/components/filter/FilterPrimitiveComponent.h"

namespace donner::svg::components {

/**
 * Parse a filter attribute that takes a single `<number>`, with optional CSS white space and
 * comments around it.
 *
 * @param value Attribute value.
 * @return The number, or \c std::nullopt if \p value has anything else in it.
 */
std::optional<double> ParseFilterNumber(std::string_view value);

/**
 * Parse a filter attribute that takes `<number-optional-number>` (one or two numbers separated by
 * CSS white space or a single comma, with optional surrounding CSS white space/comments and an
 * optional trailing comma).
 *
 * @param value Attribute value.
 * @return The pair `(x, y)` (repeating `x` when only one number is given), or \c std::nullopt if
 * \p value is empty, malformed, or has extra data.
 */
std::optional<Vector2d> ParseFilterNumberPair(std::string_view value);

/**
 * Parse the `kernelUnitLength` attribute of \ref xml_feConvolveMatrix, \ref xml_feDiffuseLighting
 * and \ref xml_feSpecularLighting, one or two numbers above zero.
 *
 * @param value Attribute value.
 * @return The length along each axis, or \c std::nullopt if \p value is invalid or has a number
 * that is not above zero, which both have the same effect as a missing attribute.
 */
std::optional<Vector2d> ParseKernelUnitLength(std::string_view value);

/**
 * Parse one attribute into the parameters of a filter element. The document parser and the typed
 * DOM accessors share these overloads, one for each element with its own attributes.
 *
 * Values follow the CSS syntax rules: comments are accepted, and escapes in keywords. A missing
 * part or an invalid value sets the initial value.
 *
 * @param component Parameters to update.
 * @param name Attribute name, without a namespace.
 * @param value Attribute value.
 * @return False if this overload does not handle \p name.
 */
bool ParseFilterAttribute(FEGaussianBlurComponent& component, std::string_view name,
                          std::string_view value);
/// \copydoc ParseFilterAttribute(FEGaussianBlurComponent&, std::string_view, std::string_view)
bool ParseFilterAttribute(FEDropShadowComponent& component, std::string_view name,
                          std::string_view value);
/// \copydoc ParseFilterAttribute(FEGaussianBlurComponent&, std::string_view, std::string_view)
bool ParseFilterAttribute(FEColorMatrixComponent& component, std::string_view name,
                          std::string_view value);
/// \copydoc ParseFilterAttribute(FEGaussianBlurComponent&, std::string_view, std::string_view)
bool ParseFilterAttribute(FEFuncComponent& component, std::string_view name,
                          std::string_view value);
/// \copydoc ParseFilterAttribute(FEGaussianBlurComponent&, std::string_view, std::string_view)
bool ParseFilterAttribute(FEConvolveMatrixComponent& component, std::string_view name,
                          std::string_view value);
/// \copydoc ParseFilterAttribute(FEGaussianBlurComponent&, std::string_view, std::string_view)
bool ParseFilterAttribute(FEDiffuseLightingComponent& component, std::string_view name,
                          std::string_view value);
/// \copydoc ParseFilterAttribute(FEGaussianBlurComponent&, std::string_view, std::string_view)
bool ParseFilterAttribute(FESpecularLightingComponent& component, std::string_view name,
                          std::string_view value);
/// \copydoc ParseFilterAttribute(FEGaussianBlurComponent&, std::string_view, std::string_view)
bool ParseFilterAttribute(LightSourceComponent& component, std::string_view name,
                          std::string_view value);
/// \copydoc ParseFilterAttribute(FEGaussianBlurComponent&, std::string_view, std::string_view)
bool ParseFilterAttribute(FEDisplacementMapComponent& component, std::string_view name,
                          std::string_view value);
/// \copydoc ParseFilterAttribute(FEGaussianBlurComponent&, std::string_view, std::string_view)
bool ParseFilterAttribute(FEMorphologyComponent& component, std::string_view name,
                          std::string_view value);
/// \copydoc ParseFilterAttribute(FEGaussianBlurComponent&, std::string_view, std::string_view)
bool ParseFilterAttribute(FETurbulenceComponent& component, std::string_view name,
                          std::string_view value);
/// \copydoc ParseFilterAttribute(FEGaussianBlurComponent&, std::string_view, std::string_view)
/// Returns false for `href`, which also depends on `xlink:href`.
bool ParseFilterAttribute(FEImageComponent& component, std::string_view name,
                          std::string_view value);

}  // namespace donner::svg::components
