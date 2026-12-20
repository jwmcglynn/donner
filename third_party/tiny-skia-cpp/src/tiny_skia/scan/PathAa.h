#pragma once

#include <cstdint>

#include "tiny_skia/Blitter.h"
#include "tiny_skia/Geom.h"
#include "tiny_skia/LinearPathBudget.h"
#include "tiny_skia/Path.h"

namespace tiny_skia {

namespace scan {
namespace path_aa {

void fillPath(const Path& path, FillRule fillRule, const ScreenIntRect& clip, Blitter& blitter,
              const Rect* deviceAaClip = nullptr, bool strokeOutline = false,
              LinearPathBudget* polygonBudget = nullptr);

void fillPathImpl(const Path& path, FillRule fillRule, const IntRect& bounds,
                  const ScreenIntRect& clipRect, std::int32_t startY, std::int32_t stopY,
                  std::int32_t shiftEdgesUp, bool pathContainedInClip, Blitter& blitter);

}  // namespace path_aa
}  // namespace scan

}  // namespace tiny_skia
