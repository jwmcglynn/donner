#pragma once
/// @file
/// Shared five-part parity oracle comparing an edited SVGDocument against a fresh parse of its
/// source text across tree structure, text content, typed SVG state, node source positions, and
/// document revision.

#include <cstdint>
#include <ostream>
#include <string>
#include <vector>

#include "donner/svg/SVGDocument.h"
#include "donner/svg/parser/SVGParser.h"

namespace donner::svg::tests {

/// Category of parity disagreement between an edited document and a fresh parse of its source.
enum class ParityMismatchCategory {
  SourceParse,    ///< Edited document's source text failed to parse cleanly.
  Tree,           ///< XML/SVG tree structure, tag names, namespaces, attributes, or links differ.
  Text,           ///< Node text, CDATA, comments, or projected text/style/descriptive content.
  TypedState,     ///< Authored typed getters, computed styles, or render instances differ.
  NodePositions,  ///< XML node or attribute source ranges differ or are out of bounds.
  Revision,       ///< Document mutation revision failed to advance or changed on refusal.
};

/// Format a parity mismatch category for test diagnostics.
std::ostream& operator<<(std::ostream& os, ParityMismatchCategory category);

/// One recorded disagreement found by the parity oracle.
struct ParityMismatch {
  ParityMismatchCategory category;  ///< Which parity dimension disagreed.
  std::string path;                 ///< Tree path or context label where the difference occurred.
  std::string detail;               ///< Expected-vs-actual explanation.

  /// Equality comparison for matchers and assertions.
  bool operator==(const ParityMismatch& other) const = default;
};

/// Format a parity mismatch for GoogleTest failure output.
std::ostream& operator<<(std::ostream& os, const ParityMismatch& mismatch);

/// Complete result of a parity check.
struct ParityReport {
  std::vector<ParityMismatch> mismatches;  ///< All disagreements found across enabled dimensions.

  /// Returns true when no parity disagreements were found.
  bool ok() const { return mismatches.empty(); }

  /// Returns true when at least one mismatch in \p category was recorded.
  bool hasCategory(ParityMismatchCategory category) const;
};

/// Format a parity report listing every recorded mismatch.
std::ostream& operator<<(std::ostream& os, const ParityReport& report);

/// Configuration controlling which parity dimensions are checked.
struct DocumentParityOptions {
  parser::SVGParser::Options parseOptions{};  ///< Options used when reparsing `edited.source()`.
  bool checkTree = true;                      ///< Compare XML/SVG tree structure and attributes.
  bool checkText = true;                      ///< Compare node text and SVG text projections.
  bool checkTypedState = true;                ///< Compare typed getters and prepared render state.
  bool checkNodePositions = true;             ///< Compare XML node and attribute source ranges.
  bool checkRevision = true;                  ///< Check document revision against `beforeRevision`.
  bool checkPreparedRenderState = true;       ///< Compare PositionedStyles and RenderInstances.
  bool expectMutation = true;  ///< True if revision must increase; false if unchanged.
};

/**
 * Compare \p edited directly against \p fresh across all enabled parity dimensions.
 *
 * @param edited Edited document to verify.
 * @param fresh Reference document (typically parsed fresh from `edited.source()`).
 * @param beforeRevision Document revision captured immediately before the edit.
 * @param options Which dimensions and revision expectations to check.
 */
ParityReport CompareDocumentsParity(SVGDocument& edited, SVGDocument& fresh,
                                    std::uint64_t beforeRevision,
                                    const DocumentParityOptions& options = {});

/**
 * Parse `edited.source()` from scratch using `options.parseOptions` and compare \p edited against
 * the freshly parsed document across all enabled parity dimensions.
 *
 * @param edited Edited document to verify.
 * @param beforeRevision Document revision captured immediately before the edit.
 * @param options Parser options and parity checks to run.
 */
ParityReport CompareEditedDocumentToFreshParse(SVGDocument& edited, std::uint64_t beforeRevision,
                                               const DocumentParityOptions& options = {});

}  // namespace donner::svg::tests
