#pragma once
/// @file

#include <string_view>

#include "donner/base/EcsRegistry.h"
#include "donner/svg/components/animation/AnimationResourceBudget.h"

namespace donner::svg::components {

/** Resolve an attached animation reference with bounded document traversal.
 * @param registry Document storage.
 * @param id Referenced ID, without a fragment prefix.
 * @param budget Shared sample or event allowance. Rejection is sticky.
 * @return Attached entity, or null for a missing ID or rejected lookup. Inspect budget.rejected()
 * to distinguish exhaustion from an ordinary missing reference.
 */
Entity FindAnimationReference(Registry& registry, std::string_view id,
                              AnimationResourceBudget& budget);

/**
 * Resolves a same-document URL such as `#id` to an attached element while charging search work. The
 * fragment is matched as \ref FindAttachedEntityByFragment does.
 *
 * @param registry Registry to search.
 * @param href Authored URL.
 * @param budget Reference-work budget to charge.
 * @return The target, or `entt::null` if the URL is external, names no element or exceeds the
 *   budget.
 */
Entity FindAnimationReferenceByUrl(Registry& registry, std::string_view href,
                                   AnimationResourceBudget& budget);

}  // namespace donner::svg::components
