#pragma once
/// @file

#include <optional>
#include <string_view>
#include <vector>

#include "donner/base/EcsRegistry.h"
#include "donner/css/Selector.h"
#include "donner/svg/SVGElement.h"

namespace donner::svg::details {

/**
 * Find the first descendant of \p root that matches \p selector.
 *
 * The caller must already hold appropriate document access for \p root.
 *
 * @param selector Parsed CSS selector.
 * @param root Root element whose descendants should be searched.
 */
std::optional<SVGElement> QuerySelectorSearch(const css::Selector& selector, EntityHandle root);

/// Test seam that uses an explicitly reduced shared traversal budget.
std::optional<SVGElement> QuerySelectorSearch(const css::Selector& selector, EntityHandle root,
                                              css::SelectorTraversalBudget& traversalBudget);

/**
 * Find every descendant of \p root that matches \p selector, in document order.
 *
 * Shadow tree roots are not traversed. The caller must already hold appropriate document access
 * for \p root.
 *
 * @param selector Parsed CSS selector.
 * @param root Root element whose descendants should be searched; it is not itself a candidate.
 * @return Matches in document order, or an empty vector if the traversal budget is exhausted.
 */
std::vector<SVGElement> QuerySelectorAllSearch(const css::Selector& selector, EntityHandle root);

/// Test seam that uses an explicitly reduced shared traversal budget; the result is empty when
/// that budget is exhausted.
std::vector<SVGElement> QuerySelectorAllSearch(const css::Selector& selector, EntityHandle root,
                                               css::SelectorTraversalBudget& traversalBudget);

/**
 * Returns true if \p element matches \p selector, with `:scope` bound to \p element.
 *
 * The caller must already hold appropriate document access for \p element.
 */
bool MatchesSelector(const css::Selector& selector, EntityHandle element);

/// Test seam that uses an explicitly reduced traversal budget; returns false when it is exhausted.
bool MatchesSelector(const css::Selector& selector, EntityHandle element,
                     css::SelectorTraversalBudget& traversalBudget);

/**
 * Find the nearest inclusive ancestor of \p element that matches \p selector, with `:scope`
 * bound to \p element. One traversal budget is shared across all candidates.
 *
 * The caller must already hold appropriate document access for \p element.
 */
std::optional<SVGElement> ClosestSearch(const css::Selector& selector, EntityHandle element);

/// Test seam that uses an explicitly reduced shared traversal budget; returns `std::nullopt` when
/// it is exhausted.
std::optional<SVGElement> ClosestSearch(const css::Selector& selector, EntityHandle element,
                                        css::SelectorTraversalBudget& traversalBudget);

/**
 * Find the first element in document order within the inclusive subtree of \p root whose id is
 * exactly \p id. Shadow tree roots are not traversed, and an empty \p id matches nothing.
 *
 * The caller must already hold appropriate document access for \p root.
 */
std::optional<SVGElement> FindElementById(std::string_view id, EntityHandle root);

/**
 * Like \ref FindElementById, but \p root itself is not a candidate, only its descendants.
 *
 * The caller must already hold appropriate document access for \p root.
 */
std::optional<SVGElement> FindDescendantById(std::string_view id, EntityHandle root);

}  // namespace donner::svg::details
