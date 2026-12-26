#pragma once
/// @file

#include "donner/base/EcsRegistry.h"
#include "donner/svg/renderer/AnimationPresentation.h"

namespace donner::svg::components {

/// Restore authored resource references before rebuilding their presentation trees.
/// @param registry Document storage with write access held.
/// @param target One target, or null to restore the whole document.
void RestoreAnimationReferences(Registry& registry, Entity target = entt::null);

/// Invalidate derived resources when the final sampled reference changed. Images that may not be
/// reused in a later frame are invalidated in the first pass of every frame. The second pass keeps
/// such an image if its reference is the one that this frame loaded.
/// Call during a full rebuild, after old shadow instances have been torn down.
/// @param registry Document storage with write access held.
/// @param pass The pass of the frame that applied the references.
void FinalizeAnimationReferences(Registry& registry, AnimationPass pass);

/// Apply sampled resource references before shadow-tree expansion and resource loading.
/// @param registry Document storage with sampled animation values.
/// @return False if restoration storage exceeds the shared animation budget.
bool ApplyAnimationReferences(Registry& registry);

}  // namespace donner::svg::components
