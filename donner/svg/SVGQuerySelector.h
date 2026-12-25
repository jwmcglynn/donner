#pragma once
/// @file

#include <optional>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include "donner/base/DomError.h"
#include "donner/base/EcsRegistry.h"
#include "donner/base/Expected.h"
#include "donner/css/Selector.h"
#include "donner/css/parser/SelectorParser.h"
#include "donner/css/selectors/SelectorMatchOptions.h"
#include "donner/svg/SVGElement.h"

namespace donner::svg::details {

/**
 * Parse \p selector and run \p search with it and a fresh traversal budget.
 *
 * @param selector CSS selector string.
 * @param search Called as `search(const css::Selector&, css::SelectorTraversalBudget&)`.
 * @return The result of \p search, `SyntaxError` if \p selector is invalid, or `OperationError` if
 *   the budget is exhausted.
 */
template <typename Search>
auto SearchWithSelector(std::string_view selector, Search&& search)
    -> Expected<std::invoke_result_t<Search, const css::Selector&, css::SelectorTraversalBudget&>,
                DomError> {
  auto parsed = css::parser::SelectorParser::Parse(selector);
  if (parsed.hasError()) {
    return Unexpected(DomError{DomErrorType::SyntaxError, std::move(parsed.error().reason)});
  }

  css::SelectorTraversalBudget budget;
  auto result = std::forward<Search>(search)(std::as_const(parsed.result()), budget);
  if (budget.rejected()) {
    return Unexpected(DomError{DomErrorType::OperationError, "Selector work limit reached"});
  }
  return result;
}

/**
 * Find the first descendant of \p root that matches \p selector.
 *
 * The caller must already hold appropriate document access for \p root.
 *
 * @param selector Parsed CSS selector.
 * @param root Root element whose descendants should be searched.
 * @param traversalBudget Work limit; the result is empty when it is exhausted.
 */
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
 * @param traversalBudget Work limit for the whole search.
 * @return Matches in document order, or an empty vector if the traversal budget is exhausted.
 */
std::vector<SVGElement> QuerySelectorAllSearch(const css::Selector& selector, EntityHandle root,
                                               css::SelectorTraversalBudget& traversalBudget);

/**
 * Returns true if \p element matches \p selector, with `:scope` bound to \p element.
 *
 * The caller must already hold appropriate document access for \p element.
 *
 * @param selector Parsed CSS selector.
 * @param element Element to test.
 * @param traversalBudget Work limit; the result is false when it is exhausted.
 */
bool MatchesSelector(const css::Selector& selector, EntityHandle element,
                     css::SelectorTraversalBudget& traversalBudget);

/**
 * Find the nearest inclusive ancestor of \p element that matches \p selector, with `:scope`
 * bound to \p element. One traversal budget is shared across all candidates.
 *
 * The caller must already hold appropriate document access for \p element.
 *
 * @param selector Parsed CSS selector.
 * @param element Element to start from.
 * @param traversalBudget Work limit; the result is empty when it is exhausted.
 */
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
