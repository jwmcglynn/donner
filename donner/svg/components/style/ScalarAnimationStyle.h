#pragma once
/// @file

#include "donner/base/EcsRegistry_fwd.h"
#include "donner/base/ParseWarningSink.h"
#include "donner/svg/components/style/ComputedStyleComponent.h"

namespace donner::svg::components {
class AnimationResourceBudget;
class StyleResourceBudget;

/** Resolve scalar animation stacks and resource opacities in the final instance cascade.
 * @param animationBudget Contextual animation allowance for a serial cascade, or null for static
 * content.
 * @param registry Document storage with write access held.
 * @param dataEntity Authored data source, including for shadow instances.
 * @param parent Completed parent style, or null for the root.
 * @param properties Locally cascaded properties, updated at animation priority.
 * @param budget Shared style work budget.
 * @param warnings Receives invalid resource-style diagnostics.
 * @return Canonical resource opacity values for this instance.
 */
ComputedResourceOpacities ApplyScalarAnimationStyles(
    const Registry& registry, AnimationResourceBudget* animationBudget, Entity dataEntity,
    const ComputedStyleComponent* parent, PropertyRegistry& properties, StyleResourceBudget& budget,
    ParseWarningSink& warnings);

/**
 * Applies an animated `pathLength` attribute to the `path-length` property, whose presentation
 * attribute it is. The attribute is a number, which is a length in pixels in the property.
 *
 * @param registry Document storage with write access held.
 * @param animationBudget Contextual animation allowance for a serial cascade, or null for static
 *   content.
 * @param styleEntity Presented entity (including shadow instances) for font-metric lookup.
 * @param dataEntity Authored data source, including for shadow instances.
 * @param rootFontSizePx Computed font size of the root element.
 * @param properties Properties of this instance with inherited values and a computed font size,
 *   updated at animation priority.
 */
void ApplyAnimatedPathLength(const Registry& registry, AnimationResourceBudget* animationBudget,
                             Entity styleEntity, Entity dataEntity, double rootFontSizePx,
                             PropertyRegistry& properties);

}  // namespace donner::svg::components
