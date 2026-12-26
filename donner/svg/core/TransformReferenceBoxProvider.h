#pragma once
/// @file

#include <optional>

#include "donner/base/Box.h"
#include "donner/base/EcsRegistry.h"

namespace donner::svg {

/**
 * Registry context callback that computes an element's local object bounding box (`fill-box`) or
 * stroke bounding box (`stroke-box`) in the element's own coordinate space before its `transform`
 * is applied.
 *
 * Registered on `Registry::ctx()` by `ShapeSystem` so `LayoutSystem` can resolve `transform-box`
 * without taking a build dependency on `ShapeSystem` or `TextEngine`.
 */
struct TransformReferenceBoxProvider {
  using ResolveFn = std::optional<Box2d> (*)(Registry&, Entity, bool includeStroke);

  ResolveFn resolve = nullptr;  ///< Resolves the element's local fill-box or stroke-box.
};

}  // namespace donner::svg
