#pragma once
/// @file

#include "donner/base/Box.h"
#include "donner/base/EcsRegistry.h"

namespace donner::svg::components {

/// Which parts of an element \ref ComputeBoundingBox includes (SVG 2 `SVGBoundingBoxOptions`).
struct BoundingBoxOptions {
  bool fill = true;      ///< Include shape geometry and text glyph cells.
  bool stroke = false;   ///< Include stroke shapes, ignoring dash patterns.
  bool markers = false;  ///< Include the content of markers rendered on shapes.
  bool clipped = false;  ///< Intersect with clipping paths and `overflow` clips.
};

/**
 * Compute the bounding box of an element in its user coordinate system, following the algorithm
 * of SVG 2 section 8.10 (coords.html#BoundingBoxes).
 *
 * The element is measured as if it were rendered, while descendants that are not rendered are
 * skipped. The document's render tree must be instantiated first, so that `use` shadow trees,
 * computed styles and shape paths exist.
 *
 * @param handle Element to measure.
 * @param options Which parts of the element to include.
 * Markers, clip paths and `use` targets nest at most 64 deep, and content measured inside nested
 * references is limited to 16384 elements; a query that exceeds that limit reports a zero box.
 *
 * @return The box, or a zero box at the origin when nothing contributes.
 */
Box2d ComputeBoundingBox(EntityHandle handle, const BoundingBoxOptions& options);

}  // namespace donner::svg::components
