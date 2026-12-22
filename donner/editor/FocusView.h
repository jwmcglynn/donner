#pragma once
/// @file

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

#include "donner/svg/SVGDocument.h"
#include "donner/svg/SVGElement.h"

namespace donner::editor {

/// Maximum elements retained while expanding one source-focus reference graph.
inline constexpr std::size_t kMaximumFocusElements = 1024;

/// Maximum source-reference connectors retained by one focus partition.
inline constexpr std::size_t kMaximumFocusReferenceLinks = 1024;

/// Maximum retained source-line ranges in each focus partition class.
inline constexpr std::size_t kMaximumFocusLineRanges = 4096;

/// Maximum source lines indexed by one focus computation.
inline constexpr std::size_t kMaximumFocusLineStarts = 64 * 1024;

/// Maximum aggregate node and rule visits during one focus computation.
inline constexpr std::size_t kMaximumFocusTraversalWork = 64 * 1024;

/// Maximum recursive traversal depth accepted by focus helpers.
inline constexpr std::size_t kMaximumFocusTraversalDepth = 256;

/// Maximum source-reference connector layouts evaluated in one editor frame.
inline constexpr std::size_t kMaximumFocusReferenceLayoutsPerFrame = 256;

/// Half-open line range in zero-based editor line coordinates.
struct LineRange {
  int startLine = 0;  ///< First included line.
  int endLine = 0;    ///< First excluded line.

  /// Equality operator.
  bool operator==(const LineRange& other) const = default;
};

/// Zero-based source coordinate in logical editor lines and columns.
struct SourcePoint {
  int line = 0;    ///< Source line.
  int column = 0;  ///< Source column.

  /// Equality operator.
  bool operator==(const SourcePoint& other) const = default;
};

/// View-only connector from a source reference to the referenced source target.
struct FocusReferenceLink {
  SourcePoint from;  ///< Location of the source reference token.
  SourcePoint to;    ///< Location of the referenced source target.

  /// Equality operator.
  bool operator==(const FocusReferenceLink& other) const = default;
};

/// View-only source-pane partition for selected-element focus mode.
struct FocusPartition {
  std::vector<LineRange> fullColor;                ///< Immediate selected source spans.
  std::vector<LineRange> referenceColor;           ///< Referenced/referencing source spans.
  std::vector<LineRange> dimmed;                   ///< Ancestor opening/closing tag context.
  std::vector<LineRange> hidden;                   ///< Lines hidden by focus mode.
  std::vector<FocusReferenceLink> referenceLinks;  ///< Attribute-reference connectors.
  std::size_t traversalWork = 0;                   ///< Aggregate nodes and rules visited.
  bool resourceLimitExceeded = false;              ///< True when focus analysis was truncated.

  /// Return true when the partition should be treated as "show everything".
  [[nodiscard]] bool empty() const {
    return fullColor.empty() && referenceColor.empty() && dimmed.empty() && hidden.empty() &&
           referenceLinks.empty();
  }
};

/// Focus information for a stylesheet rule under the source cursor.
struct StyleFocus {
  FocusPartition partition;                       ///< Source-pane partition for the matched rule.
  std::vector<svg::SVGElement> impactedElements;  ///< Elements matched by the selected rule.
  bool reverseReferenceExpansionSuppressed = false;  ///< True when too many matches fan out.
};

/// Distinct same-document references related to the active selection.
struct ReferenceHighlightSummary {
  /// Elements directly referenced by the active selection.
  std::vector<svg::SVGElement> referencedElements;
  /// Elements that directly reference the active selection.
  std::vector<svg::SVGElement> referencingElements;
  std::size_t traversalWork = 0;       ///< Aggregate nodes and selected entities visited.
  bool resourceLimitExceeded = false;  ///< True when summary construction was truncated.

  /// Number of references represented by this summary.
  [[nodiscard]] std::size_t totalCount() const {
    return referencedElements.size() + referencingElements.size();
  }
};

/**
 * Compute the source-pane focus partition for \p selected.
 *
 * @param document Source-backed SVG document containing \p selected.
 * @param selected Element whose source should remain fully visible.
 * @return Line partition for the source view, or an empty partition if source locations are absent.
 */
[[nodiscard]] FocusPartition ComputeFocusPartition(const svg::SVGDocument& document,
                                                   const svg::SVGElement& selected);

/**
 * Compute the source-pane focus partition for \p selectedElements.
 *
 * @param document Source-backed SVG document containing \p selectedElements.
 * @param selectedElements Elements whose source should remain fully visible.
 * @return Line partition for the source view, or an empty partition if source locations are absent.
 */
[[nodiscard]] FocusPartition ComputeFocusPartition(
    const svg::SVGDocument& document, std::span<const svg::SVGElement> selectedElements);

/**
 * Compute source-pane and canvas focus information for a stylesheet rule under \p sourceOffset.
 *
 * @param document Source-backed SVG document to inspect.
 * @param sourceOffset Byte offset in \p document source.
 * @param selection Current editor selection for element-dependent custom properties.
 * @return Style focus information, or \c std::nullopt when \p sourceOffset is not inside a
 * source-backed stylesheet rule.
 */
[[nodiscard]] std::optional<StyleFocus> ComputeStyleFocusAtSourceOffset(
    const svg::SVGDocument& document, std::size_t sourceOffset,
    std::span<const svg::SVGElement> selection = {});

/**
 * Compute a focus partition for a stylesheet rule under \p sourceOffset.
 *
 * When \p sourceOffset is inside an author `<style>` rule, the resulting focus set shows the
 * matched rule, elements impacted by that selector, their ancestor context, and resources
 * referenced by the rule. Returns \c std::nullopt when the offset is not inside a source-backed
 * stylesheet rule.
 *
 * @param document Source-backed SVG document to inspect.
 * @param sourceOffset Byte offset in \p document source.
 */
[[nodiscard]] std::optional<FocusPartition> ComputeStyleFocusPartitionAtSourceOffset(
    const svg::SVGDocument& document, std::size_t sourceOffset);

/**
 * Compute direct forward and reverse reference elements for \p selectedElements.
 *
 * Forward references are same-document URL/href/CSS declaration refs from the selected elements.
 * Reverse references are elements whose URL/href/CSS declaration refs point at a selected resource.
 *
 * @param document Source-backed SVG document containing \p selectedElements.
 * @param selectedElements Elements whose related refs should be summarized.
 */
[[nodiscard]] ReferenceHighlightSummary ComputeReferenceHighlightSummary(
    const svg::SVGDocument& document, std::span<const svg::SVGElement> selectedElements);

/// Per-table lookup probe counts recorded during focus queries on the calling thread, for tests
/// verifying that per-element table lookups do not grow linearly with the document.
struct FocusLookupProbes {
  std::uint64_t visitedElements = 0;       ///< Probes into `visitedElements`.
  std::uint64_t elementReferenceKeys = 0;  ///< Probes into `elementReferenceKeys`.
  std::uint64_t cssLinkKeys = 0;           ///< Probes into `cssLinkKeys`.
  std::uint64_t variableGroupIndices = 0;  ///< Probes into `variableGroupIndices`.
  std::uint64_t cssRuleIndex = 0;          ///< Probes into `CssRuleReferenceIndex`.
};

/// Reset the calling thread's focus-table lookup probe counters.
void ResetFocusLookupProbesForTesting();

/// Calling thread's focus-table lookup probe counters accumulated since reset.
[[nodiscard]] FocusLookupProbes FocusLookupProbesForTesting();

}  // namespace donner::editor
