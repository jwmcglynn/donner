#pragma once
/// @file

#include <optional>

#include "donner/base/EcsRegistry.h"
#include "donner/base/RcString.h"
#include "donner/svg/components/layout/TransformComponent.h"

namespace donner::svg::components {

/// The passes of one frame that apply animations.
enum class AnimationPass {
  BeforeResources,  ///< The first pass. The resources of the frame are loaded after it.
  AfterResources,   ///< A second pass, once the fonts are loaded. Nothing is loaded after it.
};

class AnimationResourceBudget;

/// Admit geometry restoration storage before applying any presentation mutation.
/// @param registry Document storage with sampled animation values.
/// @param budget Shared output and restoration allocation envelope.
/// @return False if any geometry backup would exceed the envelope.
bool ReserveAnimationGeometryBackups(Registry& registry, AnimationResourceBudget& budget);

/// Get the transform that \p entity has without animation, even while an animated one is presented.
/// @param registry Document storage.
/// @param entity Element to query.
/// @return The component, or null if the element has no transform component.
const TransformComponent* BaseTransform(const Registry& registry, Entity entity);

/// Restore the target's base values before a typed DOM setter modifies them.
/// @param registry Document storage with write access held.
/// @param entity Target of the impending authored mutation.
void RestoreAnimationPresentationForMutation(Registry& registry, Entity entity);

/// Read the authored `href` of an element whose `href` an animation may currently override.
/// @param handle Reference-bearing element.
/// @return Authored reference, or nullopt when unset.
std::optional<RcString> AuthoredReferenceValue(EntityHandle handle);

/// Restore authored presentation before building reference trees and base styles.
/// @param registry Document storage with write access held.
void RestoreAnimationPresentation(Registry& registry);

/// Sample animation and apply reversible style, geometry, and transform presentation values.
/// @param registry Document storage, held with write access by render preparation.
/// @param pass The pass of the frame.
void ApplyAnimationPresentation(Registry& registry, AnimationPass pass);

}  // namespace donner::svg::components
