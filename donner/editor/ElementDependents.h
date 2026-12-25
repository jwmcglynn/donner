#pragma once
/// @file
///
/// Counts the elements that depend on a set of element subtrees through an id reference, so a
/// destructive edit such as Delete can tell the user what it would break before it runs.

#include <cstddef>
#include <ostream>
#include <span>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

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
 *   templates, `<feImage>` and `<textPath>` sources, and animation targets.
 * - The references in `values`, `from`, `to` and `by` of an animation of `href`.
 * - Syncbase and event-base ids in animation `begin` and `end` lists (`other.end`,
 *   `other.click`), read with the engine's timing-list parser.
 * - CSS `url(#id)` values in presentation attributes and the `style` attribute, parsed with the
 *   CSS value parser, which covers paint servers, clip paths, masks, markers and filters.
 * - The computed `fill`, `stroke`, `clip-path`, `mask`, `marker-*` and `filter` references, which
 *   adds references that come from stylesheet rules. An inherited value counts once, on the
 *   element where it differs from its parent.
 *
 * Each dependent element counts once, however many references it holds. A `url(#id)` in an
 * animation value is not read: the engine keeps it as unparsed text, and this scan does not search
 * raw text.
 *
 * @param document Document that owns every element in @p removed.
 * @param removed Roots of the subtrees that would be removed.
 * @param limits Work limits for the scan.
 */
[[nodiscard]] ElementDependents CountElementDependents(const svg::SVGDocument& document,
                                                       std::span<const svg::SVGElement> removed,
                                                       const DependentScanLimits& limits = {});

/// User-facing reason an edit that names a new element refuses after an incomplete
/// \ref CollectReferencedIds scan.
inline constexpr std::string_view kIncompleteReferenceScanRefusal =
    "This document is too large to check that a new id is unused.";

/// Every id a document defines or references, from \ref CollectReferencedIds.
struct ReferencedIds {
  /// Every id an element defines, plus the ids that the scanned references and stylesheet
  /// selectors (`#id`, `[id="x"]`) name whether or not anything defines them.
  std::unordered_set<std::string> ids;
  /// Ids named by case-insensitive selectors (`[id="x" i]`), ASCII-lowercased; every case variant
  /// of each is named.
  std::unordered_set<std::string> caseInsensitiveIds;
  /// False when a \ref DependentScanLimits limit stopped the scan, so a reference or selector
  /// beyond it may name an id missing from \ref ids. Defined ids are always read in full.
  bool complete = true;

  /// Whether @p id is defined, referenced, or named by a stylesheet selector, so a new element
  /// given that id would capture something that does not mean it. At most two hash lookups.
  [[nodiscard]] bool names(std::string_view id) const;
};

/**
 * Collect every id @p document defines or references, through the same parsed DOM and computed
 * style references \ref CountElementDependents reads, including references whose target does not
 * exist. Used to pick a fresh id that no dangling reference or selector already names.
 *
 * Every element is visited for its id without limits. Reading each element's references is
 * bounded by @p limits, and so is reading the ids that `<style>` selectors name: each such id is
 * charged as one CSS component, so a stylesheet naming a huge number of ids ends the scan
 * incomplete instead of growing \ref ReferencedIds::ids without bound. A caller that must not
 * capture an unseen reference treats an incomplete result as a refusal.
 *
 * @param document Document to scan.
 * @param limits Work limits for the reference scan.
 */
[[nodiscard]] ReferencedIds CollectReferencedIds(const svg::SVGDocument& document,
                                                 const DependentScanLimits& limits = {});

}  // namespace donner::editor
