#pragma once
/// @file

#include "donner/base/EcsRegistry.h"
#include "donner/base/RcString.h"

namespace donner::svg::components {

/**
 * Finds the \ref xml_view element with the given ID.
 *
 * Costs one map lookup.
 *
 * @param registry Document registry.
 * @param id ID to resolve.
 * @return The attached `<view>` entity, or `entt::null` when \p id is empty, matches no element, or
 *   first matches another kind of element.
 */
Entity FindViewById(const Registry& registry, const RcString& id);

/**
 * Finds the `<view>` whose attributes replace those of \p entity.
 *
 * @param registry Document registry.
 * @param entity Entity to check.
 * @return The view selected by \ref SVGDocumentContext::currentViewId when \p entity is the root
 *   `<svg>`, or `entt::null` when \p entity is another element or no view applies.
 */
Entity ViewOverridingRoot(const Registry& registry, Entity entity);

/**
 * Resolve the ID of the document's current view again, after an element with \p changedId was
 * attached, detached or renamed, or the ID was selected. The ID map does not move to another
 * element by itself then. Searches the document if \p changedId is the ID of the current view, and
 * does nothing for other IDs.
 *
 * @param registry Document registry.
 * @param changedId ID that may name another element now.
 */
void UpdateCurrentView(Registry& registry, const RcString& changedId);

/**
 * Whether \p view has a `preserveAspectRatio` attribute.
 *
 * @param registry Document registry.
 * @param view `<view>` entity.
 */
bool ViewHasPreserveAspectRatioAttribute(const Registry& registry, Entity view);

}  // namespace donner::svg::components
