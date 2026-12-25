#pragma once
/// @file

#include <cstddef>
#include <functional>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

#include "donner/base/EcsRegistry.h"
#include "donner/base/FileOffset.h"
#include "donner/css/Declaration.h"
#include "donner/css/Specificity.h"
#include "donner/css/selectors/ComplexSelector.h"
#include "donner/svg/SVGStyleElement.h"

namespace donner::svg {

class SVGDocument;
class SVGElement;

/// Diagnostic record for one stylesheet rule that matched an element.
struct SVGMatchedStyleRule {
  Entity stylesheetEntity = entt::null;  ///< Owning `<style>` or `<svg>` element key.
  std::size_t ruleIndex = 0;             ///< Index of the matched rule within the stylesheet.
  std::size_t selectorEntryIndex = 0;    ///< Index of the matched selector-list entry.
  css::Specificity specificity;          ///< Selector specificity and its cascade layer rank.
  bool isUserAgentStylesheet = false;    ///< True when this came from the built-in UA stylesheet.
  std::optional<SVGStyleElement> stylesheetElement;  ///< Typed embedded stylesheet owner.
  std::optional<SourceRange> ruleCssRange;           ///< Rule range in the parsed CSS text.
  std::optional<SourceRange> selectorCssRange;       ///< Selector range in the parsed CSS text.
  std::optional<SourceRange> ruleSourceRange;        ///< Matched rule range in SVG source.
  std::optional<SourceRange> selectorSourceRange;    ///< Matched selector branch in SVG source.
  std::vector<SourceRange> declarationSourceRanges;  ///< Declaration ranges in SVG source.

  /// Equality operator.
  bool operator==(const SVGMatchedStyleRule& other) const = default;
};

/// Parsed declaration from a matched rule and the property slots it can write.
struct SVGMatchedStyleDeclaration {
  css::Declaration declaration;              ///< Parsed declaration as authored.
  std::vector<RcString> affectedProperties;  ///< Longhands/custom properties written by it.
};

/// One exact parsed selector-list branch that matched an element.
struct SVGMatchedStyleSelector {
  css::ComplexSelector selector;       ///< Exact branch, including nested selector pseudos.
  css::Specificity specificity;        ///< Specificity and cascade layer rank used by the engine.
  bool isUserAgentStylesheet = false;  ///< True for a built-in UA rule.
  std::optional<SVGStyleElement> stylesheetElement;  ///< Owner, absent for imports and UA rules.
  std::vector<SVGMatchedStyleDeclaration> declarations;  ///< Parsed declarations in rule order.
};

/// Parsed declaration within a stylesheet rule, with an optional document source range.
struct SVGStylesheetDeclaration {
  std::size_t declarationIndex = 0;                   ///< Index within the rule.
  css::Declaration declaration;                       ///< Parsed CSS declaration.
  std::optional<SourceRange> declarationSourceRange;  ///< Declaration range in SVG source.
};

/// Stylesheet rule in a document; built-in rules have no document source ranges.
struct SVGStylesheetRule {
  bool blockClosedAtEof = false;       ///< No closing brace was authored for the rule block.
  bool isUserAgentStylesheet = false;  ///< True for a built-in rule without document source ranges.
  Entity stylesheetEntity = entt::null;                ///< Owning `<style>` or `<svg>` element key.
  std::size_t ruleIndex = 0;                           ///< Index within the stylesheet.
  std::optional<SVGStyleElement> stylesheetElement;    ///< Typed embedded stylesheet owner.
  std::optional<SourceRange> ruleCssRange;             ///< Rule range in the parsed CSS text.
  std::optional<SourceRange> selectorCssRange;         ///< Selector range in the parsed CSS text.
  std::optional<SourceRange> ruleSourceRange;          ///< Rule range in SVG source.
  std::optional<SourceRange> selectorSourceRange;      ///< Selector range in SVG source.
  std::vector<SVGStylesheetDeclaration> declarations;  ///< Rule declarations.
};

/// Stylesheet rule found at a document source offset.
struct SVGStyleRuleAtSourceOffset {
  Entity stylesheetEntity = entt::null;           ///< Owning `<style>` element key.
  std::size_t ruleIndex = 0;                      ///< Index of the source rule.
  std::optional<std::size_t> selectorEntryIndex;  ///< Selector-list entry containing the offset.
  SourceRange ruleSourceRange{FileOffset::Offset(0),
                              FileOffset::Offset(0)};  ///< Rule range in SVG source.
  SourceRange selectorSourceRange{FileOffset::Offset(0),
                                  FileOffset::Offset(0)};  ///< Selector range in SVG source.

  /// Equality operator.
  bool operator==(const SVGStyleRuleAtSourceOffset& other) const = default;
};

/// Borrow the declaration tokens of one exact authored stylesheet rule during the call.
/// @param stylesheet Embedded stylesheet owner.
/// @param ruleIndex Rule index in the parsed stylesheet.
/// @param expectedRuleRange Authored CSS range identifying the same rule.
/// @param visit Receives the stylesheet bytes and declaration span only for the callback lifetime.
/// @return True if the identified rule still matches and the visitor ran.
bool VisitAuthoredStylesheetDeclarations(
    const SVGStyleElement& stylesheet, std::size_t ruleIndex, const SourceRange& expectedRuleRange,
    const std::function<void(std::string_view, std::span<const css::Declaration>)>& visit);

/// Whether the element's prepared cascade supplies a usable value for the case-sensitive name.
/// A disjoint or unprepared document state has no answer. A valid imported value can be present
/// even when it has no source range in this document.
/// @param element Element whose prepared cascade supplies the value.
/// @param name Decoded, case-sensitive custom-property identifier.
/// @return Whether the value is usable, or \c std::nullopt when the cascade cannot answer.
std::optional<bool> HasPreparedCustomPropertyValue(const SVGElement& element,
                                                   std::string_view name);

/**
 * Aggregate work budget shared across \ref CollectMatchedStyleRules and
 * \ref CollectMatchedStyleSelectors calls in one higher-level query (such as an editor
 * focus-partition update).
 */
struct SVGStyleQueryBudget {
  /// Default aggregate selector-matching step ceiling, matching
  /// \c css::SelectorTraversalBudget::kMaximumSteps.
  static constexpr std::size_t kDefaultMaximumSteps = 4 * 1024 * 1024;

  /// Remaining selector-matching work steps available to subsequent queries.
  std::size_t remainingSteps = kDefaultMaximumSteps;
  /// Declaration limits apply across all parsed selector queries sharing this budget, including
  /// matches whose properties the caller ultimately discards.
  static constexpr std::size_t kMaximumDeclarations = 64 * 1024;
  static constexpr std::size_t kMaximumDeclarationBytes = 4 * 1024 * 1024;
  std::size_t remainingDeclarations = kMaximumDeclarations;
  std::size_t remainingDeclarationBytes = kMaximumDeclarationBytes;
  /// True once a query exhausts any limit and stops early.
  bool rejected = false;

  /// Construct a budget with the default step ceiling.
  SVGStyleQueryBudget() = default;

  /// Construct a budget with a caller-selected step ceiling.
  /// @param maximumSteps Aggregate selector-matching steps to allow.
  explicit SVGStyleQueryBudget(std::size_t maximumSteps) : remainingSteps(maximumSteps) {}
};

/// Collect stylesheet rules that match \p element.
///
/// Match collection is complete unless \p budget is exhausted, while optional document source
/// ranges are projected through a bounded annotation cache and may be absent after that cache
/// declines a stylesheet index. Use \ref MapStylesheetSourceRange for an exact individual source
/// mapping.
///
/// @param element Element to inspect.
/// @param includeDeclarations Project declaration ranges as well as the rule and selector.
/// @param budget Optional shared selector-work budget across multiple element queries.
/// @return Matched stylesheet rules in cascade scan order.
std::vector<SVGMatchedStyleRule> CollectMatchedStyleRules(const SVGElement& element,
                                                          bool includeDeclarations = true,
                                                          SVGStyleQueryBudget* budget = nullptr);

/// Collect parsed selector branches that match \p element across the complete cascade.
///
/// Unlike the source-provenance query above, this includes loaded `@import` sheets and source-less
/// rules. It returns only public CSS syntax and property names. Imported-sheet count, retained
/// declarations, selector compounds (including nested functional pseudo-classes), and selector
/// traversal are all bounded. Any refusal is atomic: the result is empty and \p budget is marked
/// rejected when supplied.
///
/// @param element Element whose applicable cascade is queried.
/// @param budget Optional shared selector-work budget across several element queries.
/// @return Matching selector branches in cascade scan order, or empty on refusal.
std::vector<SVGMatchedStyleSelector> CollectMatchedStyleSelectors(
    const SVGElement& element, SVGStyleQueryBudget* budget = nullptr);

/// Collect source-backed author stylesheet rules in \p document, optionally with the built-in user
/// agent stylesheet rules.
///
/// @param document SVG document to inspect.
/// @param includeUserAgent Include built-in rules without document source ranges. Defaults to
/// false.
/// @return Author rules and optionally built-in rules in the existing stylesheet scan order.
std::vector<SVGStylesheetRule> CollectStylesheetRules(const SVGDocument& document,
                                                      bool includeUserAgent = false);

/// Whether \p document has author stylesheet rules that the cascade can apply but
/// \ref CollectStylesheetRules and \ref CollectMatchedStyleRules do not report: rules of
/// stylesheets loaded through `@import`, and rules without document source ranges. Stylesheets that
/// are turned off with \ref SVGStyleElement::setDisabled count too. Also true when a media query
/// keeps author rules from applying, since they can apply later. Callers that must account for
/// every rule, such as an editor finding every reference to an element, treat a true result as
/// "some rules are unknown".
///
/// @param document SVG document to inspect.
bool HasAuthorStyleRulesOutsideQueries(const SVGDocument& document);

/// Collect one document-local author rule and its declarations at a source byte offset.
/// @param document SVG document to inspect.
/// @param documentSourceOffset Offset inside the complete authored CSS rule.
/// @param includeDeclarations Copy and map declaration tokens in the result.
/// @return The matching author rule, or \c std::nullopt when no rule has that source offset.
std::optional<SVGStylesheetRule> CollectStylesheetRuleAtSourceOffset(
    const SVGDocument& document, std::size_t documentSourceOffset, bool includeDeclarations = true);

/// Return true when an author stylesheet rule in \p document matches on tree position, including
/// one that a media query currently keeps from applying.
///
/// Such a rule (`#layer rect`, `svg > rect`, `rect:first-child`) can start or stop matching when an
/// element is moved to a different parent or a different place among its siblings, so a caller that
/// must not change how the document paints has to treat a move as unsafe while one exists.
///
/// The user agent stylesheet is excluded. It is a fixed part of every document, and each of its
/// position-based rules keys on the document root (`svg:not(:root)`) or on having a
/// `foreignObject` parent (`*:not(foreignObject) > svg`).
/// Moving an element between a `<g>` and the document root changes none of those, so excluding
/// them does not weaken the answer for a caller asking about such a move.
///
/// @param document SVG document to inspect.
/// @return True when any author stylesheet rule depends on tree position.
bool AuthorStyleDependsOnTreePosition(const SVGDocument& document);

/// Map a contiguous stylesheet-local CSS byte range into the original SVG source.
///
/// @param stylesheet Embedded SVG stylesheet owning this range.
/// @param cssRange Half-open byte range in the stylesheet's decoded CSS.
/// @return Original document range, or nullopt for stale, source-less, or discontinuous text.
std::optional<SourceRange> MapStylesheetSourceRange(const SVGStyleElement& stylesheet,
                                                    const SourceRange& cssRange);

/// Source ranges returned by one bounded, read-only custom-property provenance query.
struct SVGCustomPropertyDeclarationBatch {
  /// One declaration-name range per requested name, in request order.
  std::vector<std::optional<SourceRange>> declarations;
  /// Aggregate query work consumed from the caller's allowance.
  std::size_t work = 0;
  /// True when the query stopped at the aggregate work ceiling.
  bool budgetExceeded = false;
  /// True when every result is authoritative for the prepared document state.
  bool complete = false;
};

/**
 * Find the source declarations supplying several custom properties to one element.
 *
 * Matching, layer ordering, inheritance walks, and declaration scans are shared across names.
 * Input names and all cascade work consume one caller-supplied aggregate allowance. A budget
 * refusal consumes the remaining allowance and returns no partial answers. Unprepared or stale
 * document state is incomplete but does not report a budget refusal.
 *
 * Names are case sensitive. Results preserve request order and duplicates; invalid, missing,
 * guaranteed-invalid, or source-less winners have an empty result slot.
 * A request above the defensive name-count cap is refused before allocating result slots.
 *
 * @param element Concrete SVG element whose cascade supplies the values.
 * @param names Decoded custom-property identifiers, including their two leading hyphens.
 * @param maxWork Aggregate work allowed for this query.
 * @return Ordered declaration ranges and the status of the bounded query.
 */
SVGCustomPropertyDeclarationBatch FindCustomPropertyDeclarations(
    const SVGElement& element, std::span<const std::string_view> names, std::size_t maxWork);

/// Find the source span of the declaration supplying a custom property to this element.
///
/// The name is case sensitive. This read-only query uses the prepared cascade for the element.
/// Unprepared styles, missing or invalid values, and winners without document-local source
/// return no span. An inherited value points to the declaration that supplied it.
///
/// @param element Concrete SVG element whose cascade supplies the value.
/// @param name Decoded CSS custom-property identifier, including its two leading hyphens.
/// @return Half-open source byte range of the authored declaration name.
std::optional<SourceRange> FindCustomPropertyDeclaration(const SVGElement& element,
                                                         std::string_view name);

/// Find the author stylesheet rule at \p documentSourceOffset.
///
/// @param document SVG document to inspect.
/// @param documentSourceOffset Offset in the SVG document source.
/// @return Stylesheet rule at \p documentSourceOffset, or \c std::nullopt.
std::optional<SVGStyleRuleAtSourceOffset> FindStyleRuleAtSourceOffset(
    const SVGDocument& document, std::size_t documentSourceOffset);

}  // namespace donner::svg
