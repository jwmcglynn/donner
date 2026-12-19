#pragma once

#include "tiny_skia/Blitter.h"
#include "tiny_skia/Geom.h"
#include "tiny_skia/LinearPathBudget.h"
#include "tiny_skia/Path.h"

namespace tiny_skia::scan::path_aa {

/// Integrate polygon coverage into the supplied device clip. Returns false without
/// painting if the path requires curve subdivision, extreme-coordinate clipping, or more
/// intersection and scan work than the polygon converter can admit.
[[nodiscard]] bool tryFillLinearPath(const Path& path, FillRule rule, const Rect& clip, int startY,
                                     int stopY, Blitter& blitter,
                                     LinearPathBudget* polygonBudget = nullptr);

}  // namespace tiny_skia::scan::path_aa
