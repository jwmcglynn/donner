#pragma once
/// @file
///
/// Counts the elements that depend on a set of element subtrees through an id reference, so a
/// destructive edit such as Delete can tell the user what it would break before it runs.

#include <cstddef>
#include <ostream>
#include <span>

#include "donner/svg/SVGDocument.h"
#include "donner/svg/SVGElement.h"

namespace donner::editor {

/// Work limits for \ref CountElementDependents. The inputs are untrusted documents, so the scan
/// stops at these limits instead of stalling the UI thread.
struct DependentScanLimits {
  /// Elements visited across the removed subtrees and the rest of the document.
  std::size_t maxElements = 200'000;
  /// Attribute value bytes inspected for references.
  std::size_t maxAttributeBytes = 16u * 1024u * 1024u;
  /// CSS component values visited while looking for `url(#id)` references.
  std::size_t maxCssComponents = 1'000'000;
};

/// Result of \ref CountElementDependents.
struct ElementDependents {
  /// Elements outside the removed subtrees that reference an id defined inside them.
  std::size_t count = 0;
  /// False when a \ref DependentScanLimits limit stopped the scan, in which case \ref count is
  /// only a lower bound.
  bool complete = true;

  /// Equality, for tests.
  bool operator==(const ElementDependents&) const = default;
};

/// Print \ref ElementDependents for test diagnostics.
std::ostream& operator<<(std::ostream& os, const ElementDependents& dependents);

/**
 * Count the elements that reference an `id` defined inside the @p removed subtrees and are not
 * themselves inside one of them.
 *
 * References are read from the parsed DOM and the computed style, never by searching raw text:
 * - `href` and `xlink:href` fragments, which covers `<use>` targets, gradient and pattern
 *   templates, and animation targets.
 * - CSS `url(#id)` values in presentation attributes and the `style` attribute, parsed with the
 *   CSS value parser, which covers paint servers, clip paths, masks, markers and filters.
 * - The computed `fill`, `stroke`, `clip-path`, `mask`, `marker-*` and `filter` references, which
 *   adds references that come from stylesheet rules. An inherited value counts once, on the
 *   element where it differs from its parent.
 *
 * Each dependent element counts once, however many references it holds.
 *
 * @param document Document that owns every element in @p removed.
 * @param removed Roots of the subtrees that would be removed.
 * @param limits Work limits for the scan.
 */
[[nodiscard]] ElementDependents CountElementDependents(const svg::SVGDocument& document,
                                                       std::span<const svg::SVGElement> removed,
                                                       const DependentScanLimits& limits = {});

}  // namespace donner::editor
