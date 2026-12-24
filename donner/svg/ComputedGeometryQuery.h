#pragma once
/// @file

#include "donner/base/Length.h"
#include "donner/svg/SVGElement.h"

namespace donner::svg::details {

/**
 * Prepare a getter that computes the geometry of one element: load the document's fonts, bring
 * layout up to date and compute the element's style.
 *
 * Fonts are loaded first because the size of a viewport around the element can be in font units.
 * The caller holds write access. In a concurrent document, a font that the application has to fetch
 * therefore stays pending, and font units resolve without font data.
 *
 * @param handle Element anchor.
 * @return Font metrics that resolve the element's lengths.
 */
FontMetrics PrepareComputedGeometryQuery(const ElementAnchor& handle);

}  // namespace donner::svg::details
