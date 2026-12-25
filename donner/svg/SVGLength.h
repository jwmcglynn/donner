#pragma once
/// @file

#include "donner/base/DomError.h"
#include "donner/base/Expected.h"
#include "donner/base/Length.h"

namespace donner::svg {

class SVGElement;

/**
 * Resolve a length to user units, as if it were the value of an attribute of \p element. This is
 * the `value` of the SVG DOM `SVGLength` interface.
 *
 * - A percentage refers to the size of the nearest viewport around the element, in the units of its
 *   `viewBox`. The outermost \ref xml_svg element has none around it, so there it refers to the
 *   size at which the element is drawn, see \ref SVGDocument::setCanvasSize. If the document shows
 *   a \ref xml_view element with a `viewBox`, that replaces the `viewBox` of the outermost element.
 * - `em`, `ex` and the other font units use the element's computed font, and `rem` and its
 *   relatives the font of the document's root element.
 * - Viewport units such as `vw` refer to the document's viewport.
 *
 * In a \ref ThreadingMode::ConcurrentDom document, a font that the application still has to fetch
 * stays pending. Until it is loaded, font units resolve without font data.
 *
 * An element that is not in the document tree has no viewport and no computed font, so only
 * absolute units such as `px` and `in` resolve there.
 *
 * A few attributes resolve percentages in their own way, which this does not cover: `refX` and
 * `refY` of \ref xml_symbol and \ref xml_marker, `markerWidth` and `markerHeight`, and lengths in
 * `objectBoundingBox` units.
 *
 * ```
 * // Half the width of the viewport that contains the element.
 * Expected<double, DomError> x =
 *     LengthToUserUnits(element, Lengthd(50, Lengthd::Unit::Percent), Lengthd::Extent::X);
 * ```
 *
 * @param element Element that the length applies to.
 * @param length Length to resolve, which may be a `calc()` expression.
 * @param extent Which size of the viewport a percentage refers to: its width for a horizontal
 *   length such as `x`, its height for a vertical one such as `y`, or its normalized diagonal for
 *   others such as `r`.
 * @return The length in user units, or `NotSupportedError` if it is relative and \p element is not
 *   in the document tree. SVG 2 names no exception for that; this is the one that Chromium throws.
 * @see https://www.w3.org/TR/SVG2/types.html#InterfaceSVGLength
 */
[[nodiscard]] Expected<double, DomError> LengthToUserUnits(const SVGElement& element,
                                                           const Lengthd& length,
                                                           Lengthd::Extent extent);

/**
 * Express a length in another unit, so that it still resolves to the same number of user units for
 * \p element. This is `convertToSpecifiedUnits` of the SVG DOM `SVGLength` interface; to convert a
 * number of user units, pass a length with \c Lengthd::Unit::None.
 *
 * @param element Element that the length applies to.
 * @param length Length to convert, which may be a `calc()` expression.
 * @param unit Unit of the result.
 * @param extent Which size of the viewport a percentage refers to, see \ref LengthToUserUnits.
 * @return The converted length, or an error in two cases. SVG 2 names no exception for them.
 *   - `NotSupportedError`, as in Chromium, if a relative unit is involved and \p element is not in
 *     the document tree.
 *   - `OperationError` if the result is not a finite number. The usual reason is that the unit has
 *     no size for the element, for which even a zero length is refused. Examples are a percentage
 *     when the viewport is empty, and `em` when the font size is zero. Only Donner refuses this.
 *     Chromium converts to zero there, which loses the length.
 * @see https://www.w3.org/TR/SVG2/types.html#__svg__SVGLength__convertToSpecifiedUnits
 */
[[nodiscard]] Expected<Lengthd, DomError> ConvertLengthToUnit(const SVGElement& element,
                                                              const Lengthd& length,
                                                              Lengthd::Unit unit,
                                                              Lengthd::Extent extent);

}  // namespace donner::svg
