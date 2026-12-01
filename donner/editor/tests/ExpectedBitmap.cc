#include "donner/editor/tests/ExpectedBitmap.h"

#include <algorithm>
#include <cstddef>

#include "donner/base/Utils.h"

namespace donner::editor::tests {

svg::RendererBitmap ComposeExpectedFrame(svg::RendererBitmap backdrop,
                                         const svg::RendererBitmap& frame, Vector2i offset,
                                         Vector2i scale) {
  UTILS_RELEASE_ASSERT_MSG(scale.x > 0 && scale.y > 0, "scale must be positive");
  for (int y = 0; y < frame.dimensions.y * scale.y; ++y) {
    for (int x = 0; x < frame.dimensions.x * scale.x; ++x) {
      const int targetX = offset.x + x;
      const int targetY = offset.y + y;
      if (targetX < 0 || targetY < 0 || targetX >= backdrop.dimensions.x ||
          targetY >= backdrop.dimensions.y) {
        continue;
      }
      const std::size_t source = static_cast<std::size_t>(y / scale.y) * frame.rowBytes +
                                 static_cast<std::size_t>(x / scale.x) * 4u;
      if (frame.pixels[source + 3] == 0) {
        continue;
      }
      const std::size_t target = static_cast<std::size_t>(targetY) * backdrop.rowBytes +
                                 static_cast<std::size_t>(targetX) * 4u;
      std::copy_n(frame.pixels.begin() + static_cast<std::ptrdiff_t>(source), 4,
                  backdrop.pixels.begin() + static_cast<std::ptrdiff_t>(target));
    }
  }
  return backdrop;
}

}  // namespace donner::editor::tests
