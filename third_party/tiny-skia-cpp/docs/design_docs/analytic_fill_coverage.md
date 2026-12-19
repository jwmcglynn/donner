# Analytic fill coverage

**Status** Implemented
**Model** Withheld
**Created** 2026-12-19

## Summary

A path with two disjoint contours should cover each pixel just as the individual contours
do. Snapping endpoints to quarter rows moves almost horizontal lines. Rounding every piece
of a pixel separately also lets a distant vertex affect the local result.

## Goals

Preserve the input coordinates through edge setup, integrate the span between active edges,
and quantize each covered pixel once. Match the independently clipped and rounded
coverage byte on every pixel in the polygon regressions.

## Non-Goals

Keep standalone fills source-compatible. Leave non-antialiased fills and hairlines unchanged.
Curve flattening does not give an exact integral for arbitrary Bézier curves. The stroker keeps
its own grid for outlines so changing line caps, joins or the expansion path does not select a
different rounding rule.

## Next Steps

Check isolated and combined masks against a separate geometric oracle, then review renderer
differences with the existing comparison limits.

## Implementation Plan

- [x] Add a clipping and area oracle to `scan/tests/ScanPathTest.cpp`.
- [x] Keep original polygon endpoints in `scan/LinearPathAa.cpp` and register both build systems.
- [x] Integrate polygon spans in both `PathAa.cpp` fill entry points.
- [x] Keep the stroke grid through tiling and transforms in `Painter.cpp`. Use
  `Painter::fillStrokeOutline` for text chunks expanded by the renderer.
- [x] Include the small foreground triangle where the skewed shadow control clips the source.
- [x] Add winding, parity, viewport clipping, crossing, dense contour and marker area controls.
- [x] Verify the expanded suite under native and scalar configurations.
- [x] Preflight the full path and cover a zero-area line and a tall, dense arrangement.
- [x] Share the frame allowance in `LinearPathBudget.h` across drawing views, clip masks,
  retained span capture and offscreen renderers. Verify rejection before the first blit
  and reset only at a new owner frame.

## Proposed Architecture

Use the original device-space endpoints for straight paths. Keep the existing subdivision
and clipping for curves and extreme coordinates. Split rows at vertices and edge crossings.
Sweep the spans in order for the nonzero or even-odd rule. Compute span coverage from its
two boundaries at each end of the strip. Keep the fractional contributions in a row buffer
until the last strip of that row. Vertical rectangles batch their complete rows into the
existing rectangle and column blits.

Compute crossing events once for the clipped shape. Before the first blit, bound the plan
to 65,536 points, 65,536 events, 1,048,576 candidate intersections and 16,777,216
estimated work units. Count the clipped columns once for row storage and three times per integrated row for span
accumulation, flushing and clearing. A rectangle with two matching vertical edges only
needs that row work at its fractional ends. Count horizontal travel, edge visits and
an extra row of edges and pixels per cut. Charge each edge visit once for traversal
and once per bit in the edge count for boundary sorting, even when bands never
intersect. A path that exceeds any bound takes the existing scan converter before
the first pixel is written.

The renderer shares the intersection and row allowances across one frame. For each
edge in minimum-X order, binary search finds the end of its possible overlapping
neighbors. Reserve that count for all edges together before computing any crossings.
Counting uses O(n log n) time even if the path cannot fit. A later rejection leaves
already charged checks spent. The row reservation includes any strips the crossings
introduce. Rejection selects the existing scan converter before changing the target.
Once a frame declines a reservation, later fills skip even the edge setup and sorting.
Filter paint captures use the same allowance. Standalone callers without a frame
allowance retain the per-fill bounds.

## Security and Privacy

Paths can contain extreme coordinates. Check ranges before conversions, keep every row
bounded by the clipped width, and ensure each iteration advances even at coincident edges.

## Testing and Validation

Use the input floats for the oracle. Clip each polygon to each pixel, compute its area
independently with the shoelace formula, and encode each coverage byte as opaque gray. The
Donner renderer tests compare the full images and the unchanged crop with pixelmatch identity
in native and scalar modes. A failure retains the actual, expected and difference images.
Keep the bounded-work test with the standalone scan converter.

### Renderer controls

The 256 × 128 disjoint-triangle control used to change 135 pixels in its left half. Both
complete masks and the unchanged crop now match the independent calculation exactly on
native and scalar builds. The same tests cover holes and crossings within a row.

The editor's splash artwork uses polygons for the two N shapes, the E, and the lightning
highlights. In the 1,784 × 1,024 replay every one of the 4,540 changed pixel centers was
within one device pixel of one of these edges. No alpha value changed in that opaque frame.
The two small thumbnails and the outlined showcase badge also changed along straight edges.
Linux and macOS produced byte-identical PNGs for all four updated CPU references. The
comparison thresholds and the GPU references are unchanged.

The pill fixture has a triangular arrow with vertices (-4, -4), (5, 0) and (-4, 4).
Every changed pixel in the leading and trailing controls is on that arrow. Independent
clipping of its transformed edges puts the inferred coverage from the blue channel within
1.4 alpha steps, including color rounding. The previous images differed by up to 19.6.
The edited label also changes along the straight edges of the letter v in "Save changes".
The control without an icon, Chromium references and independent shape gate stay unchanged.
