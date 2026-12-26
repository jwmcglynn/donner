#pragma once
/// @file
/// Internal bridge letting the editor apply transient per-frame transform previews without
/// touching document source text or including ECS component headers.

#include "donner/base/Transform.h"
#include "donner/svg/SVGElement.h"

namespace donner::svg::internal {

/// Apply a transient parent-space transform override to \p element without mutating document
/// source text, and invalidate layout and render-tree caches.
void SetTransientElementTransform(const SVGElement& element, const Transform2d& transform);

}  // namespace donner::svg::internal
