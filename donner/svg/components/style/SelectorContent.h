#pragma once
/// @file

#include "donner/base/EcsRegistry.h"

namespace donner::css {
class SelectorTraversalBudget;
}
namespace donner::svg::components {

/// A rejected source projection leaves retained typed text authoritative.
struct SelectorRejectedTextTag {};

/**
 * Preserve the last accepted typed text when source projection rejects its replacement.
 * @param parent Element whose source content projection failed.
 */
void RejectSelectorContentProjection(EntityHandle parent);

/**
 * Accept a value-only edit without inferring a complete raw view from attached text deltas.
 * @param parent Element whose typed value projection succeeded.
 */
void AcceptSelectorTextValueProjection(EntityHandle parent);

/**
 * Replace typed text, discarding direct raw text children.
 * Call under document write access, before assigning the replacement retained string.
 * @param parent Element whose typed text is being replaced.
 */
void ResetSelectorTextContent(EntityHandle parent);

/**
 * Complete a successful content-projection pass.
 * @param parent Element whose content is being projected.
 * @param contentsReparsed True only when authored content was replaced from a new XML parse.
 */
void CompleteSelectorContentProjection(EntityHandle parent, bool contentsReparsed);

/**
 * Inspect CSS emptiness using authored children and text on the authoritative data entity.
 * @param registry Registry shared by the tree and data entities.
 * @param dataEntity Element containing authoritative text and projection metadata.
 * @param budget Shared selector-work budget, or nullptr for an unbudgeted DOM inspection.
 * @return True if no element or non-whitespace text children exist; false on budget exhaustion.
 */
bool IsSelectorEmpty(const Registry& registry, Entity dataEntity,
                     css::SelectorTraversalBudget* budget);

}  // namespace donner::svg::components
