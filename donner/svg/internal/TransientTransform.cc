#include "donner/svg/internal/TransientTransform.h"

#include "donner/svg/components/layout/LayoutSystem.h"
#include "donner/svg/renderer/RenderingContext.h"

namespace donner::svg::internal {

void SetTransientElementTransform(const SVGElement& element, const Transform2d& transform) {
  element.withWriteAccess([&transform](DocumentWriteAccess&, EntityHandle handle) {
    components::LayoutSystem().setRawEntityFromParentTransform(handle, transform);
    components::LayoutSystem().invalidate(handle);
    components::RenderingContext(*handle.registry()).invalidateRenderTree();
  });
}

}  // namespace donner::svg::internal
