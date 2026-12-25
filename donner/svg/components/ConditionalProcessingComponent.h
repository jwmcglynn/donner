#pragma once
/// @file

#include <cstddef>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

#include "donner/base/EcsRegistry.h"
#include "donner/base/RcString.h"
#include "donner/base/xml/XMLQualifiedName.h"

namespace donner::svg::components {

/**
 * Stores the SVG conditional-processing attributes (`requiredFeatures`, `requiredExtensions`,
 * `systemLanguage`) for an element. Attached only when at least one of the attributes is present.
 *
 * These attributes control whether an element renders: on a direct child of \ref xml_switch they
 * select the highest-priority matching child, and on any other rendered element they disable
 * rendering of the element (and its subtree) when they evaluate to false.
 *
 * See https://www.w3.org/TR/SVG2/struct.html#ConditionalProcessing
 */
struct ConditionalProcessingComponent {
  /**
   * Raw `requiredFeatures` attribute value. Deprecated in SVG2; always evaluates to true,
   * matching resvg's behavior. Stored so the DOM state reflects the document.
   */
  std::optional<RcString> requiredFeatures;

  /**
   * Raw `requiredExtensions` attribute value, a whitespace-separated list of extension IRIs. It
   * evaluates to true when it contains at least one IRI and every IRI is one the host declared
   * with \ref SVGDocument::setSupportedExtensions; an empty or whitespace-only value evaluates to
   * false per SVG 2 section 5.6.4, while an absent attribute evaluates to true.
   */
  std::optional<RcString> requiredExtensions;

  /**
   * Raw `systemLanguage` attribute value, a comma-separated list of BCP 47 language tags.
   * Evaluates to true if any listed tag matches a user-preferred language.
   */
  std::optional<RcString> systemLanguage;
};

/**
 * The host's answers that conditional processing evaluates against.
 *
 * A call-scoped parameter object: it borrows the language and extension lists it views, so build
 * it for one evaluation call and never store it past the lifetime of the lists it points to.
 */
struct ConditionalProcessingContext {
  /// User's preferred languages, in priority order (see \ref SVGDocument::setUserLanguages).
  std::span<const RcString> userLanguages;
  /// Extension IRIs the host declared (see \ref SVGDocument::setSupportedExtensions), sorted and
  /// without duplicates, as \ref NormalizeSupportedExtensions returns them.
  std::span<const RcString> supportedExtensions;
};

/**
 * Sort a declared extension list and drop duplicates and entries that can never match a token
 * (empty entries and entries containing whitespace).
 *
 * @param extensions Extension IRIs as the host declared them.
 * @return The list in the form \ref RequiredExtensionsSupported expects.
 */
std::vector<RcString> NormalizeSupportedExtensions(std::vector<RcString> extensions);

/**
 * Evaluates a present `requiredExtensions` attribute value: true when the value contains at least
 * one token separated by ASCII whitespace (space, tab, line feed, vertical tab, form feed and
 * carriage return) and every token equals, byte for byte, an entry of \p supportedExtensions.
 * An empty or whitespace-only value evaluates to false per SVG 2 section 5.6.4. Runs in time linear
 * in the value's length times the logarithm of the declared list's size.
 *
 * @param requiredExtensions Raw attribute value.
 * @param supportedExtensions Declared extensions, normalized by \ref NormalizeSupportedExtensions.
 */
bool RequiredExtensionsSupported(std::string_view requiredExtensions,
                                 std::span<const RcString> supportedExtensions);

/**
 * Split a `requiredExtensions` attribute value into its entries, separated by ASCII whitespace as
 * for \ref RequiredExtensionsSupported. Building the list can take almost 50 times the memory of
 * the value, so check the size of an untrusted value first.
 *
 * @param requiredExtensions Raw attribute value.
 */
std::vector<RcString> SplitRequiredExtensions(std::string_view requiredExtensions);

/**
 * Split a `systemLanguage` attribute value into its comma-separated entries, without the whitespace
 * around them and without empty entries, which \ref SystemLanguageMatches ignores. Building the
 * list can take almost 50 times the memory of the value, so check the size of an untrusted value
 * first.
 *
 * @param systemLanguage Raw attribute value.
 */
std::vector<RcString> SplitSystemLanguage(std::string_view systemLanguage);

/**
 * Return true if \p name is one of the SVG conditional-processing attributes.
 *
 * @param name Attribute name to inspect.
 * @return true if \p name is `requiredFeatures`, `requiredExtensions`, or `systemLanguage`.
 */
bool IsConditionalProcessingAttribute(const xml::XMLQualifiedNameRef& name);

/**
 * Store a conditional-processing attribute value.
 *
 * @param conditional Component to update.
 * @param name Conditional-processing attribute name.
 * @param value Raw attribute value.
 * @return true if \p name was a conditional-processing attribute and \p conditional was updated.
 */
bool SetConditionalProcessingAttribute(ConditionalProcessingComponent& conditional,
                                       const xml::XMLQualifiedNameRef& name,
                                       std::string_view value);

/**
 * Clear a conditional-processing attribute value.
 *
 * @param conditional Component to update.
 * @param name Conditional-processing attribute name.
 * @return true if \p name was a conditional-processing attribute and \p conditional was updated.
 */
bool RemoveConditionalProcessingAttribute(ConditionalProcessingComponent& conditional,
                                          const xml::XMLQualifiedNameRef& name);

/**
 * Return true if any conditional-processing attribute is still present on \p conditional.
 *
 * @param conditional Component to inspect.
 * @return true if any conditional-processing field is present.
 */
bool HasConditionalProcessingAttributes(const ConditionalProcessingComponent& conditional);

/**
 * Evaluates an element's conditional-processing attributes other than `systemLanguage`.
 *
 * - `requiredFeatures` always evaluates to true (deprecated in SVG2, ignored, matching resvg).
 * - `requiredExtensions` evaluates per \ref RequiredExtensionsSupported.
 *
 * @param conditional Conditional-processing attribute values to evaluate.
 * @param supportedExtensions Declared extensions, normalized by \ref NormalizeSupportedExtensions.
 * @return true if the non-language attributes evaluate to true.
 */
bool NonLanguageConditionalProcessingPasses(const ConditionalProcessingComponent& conditional,
                                            std::span<const RcString> supportedExtensions);

/**
 * Evaluates an element's conditional-processing attributes.
 *
 * - `requiredFeatures` always evaluates to true (deprecated in SVG2, ignored, matching resvg).
 * - `requiredExtensions` evaluates per \ref RequiredExtensionsSupported.
 * - `systemLanguage` evaluates to true if any comma-separated tag equals a user language or is a
 *   sub-tag of it (e.g. both "en" and "en-GB" match the user language "en"). An empty language
 *   list disables all `systemLanguage` matches. `<switch>` child selection ranks by priority
 *   instead; see \ref SystemLanguageMatchRank.
 *
 * @param conditional Conditional-processing attribute values to evaluate.
 * @param context User languages and declared extensions to evaluate against.
 * @return true if all present attributes evaluate to true (the element may render).
 */
bool EvaluateConditionalProcessing(const ConditionalProcessingComponent& conditional,
                                   const ConditionalProcessingContext& context);

/**
 * Overload of \ref EvaluateConditionalProcessing with the default user language list of
 * `{"en"}`, matching resvg's default (the resvg-test-suite goldens are rendered with it), and no
 * declared extensions.
 *
 * @param conditional Conditional-processing attribute values to evaluate.
 * @return true if all present attributes evaluate to true (the element may render).
 */
bool EvaluateConditionalProcessing(const ConditionalProcessingComponent& conditional);

/**
 * Evaluates a single `systemLanguage` attribute value against the user-preferred language.
 *
 * @param systemLanguage Comma-separated list of BCP 47 language tags (e.g. "ru, en").
 * @param userLanguage User-preferred language tag to match against (e.g. "en"). A document tag
 *   matches if it equals \p userLanguage or starts with `userLanguage + "-"`, compared
 *   case-insensitively.
 * @return true if any tag in the list matches the user language.
 */
bool SystemLanguageMatches(std::string_view systemLanguage, std::string_view userLanguage);

/**
 * Returns the index of the highest-priority user-preferred language matched by a
 * `systemLanguage` attribute value, for priority-ordered `<switch>` child selection.
 *
 * @param systemLanguage Comma-separated list of BCP 47 language tags (e.g. "ru, en").
 * @param userLanguages User's preferred languages, in priority order (see \ref
 *   SVGDocument::setUserLanguages). Lower indices are higher priority.
 * @return Index into \p userLanguages of the best match per \ref SystemLanguageMatches, or
 *   `std::nullopt` when nothing matches. An empty list matches nothing.
 */
std::optional<size_t> SystemLanguageMatchRank(std::string_view systemLanguage,
                                              std::span<const RcString> userLanguages);

/**
 * Select the direct child of a \ref xml_switch that renders. Language-conditioned children before
 * the first unconditional child are ranked by user preference, with document order breaking
 * ties. An unconditional child matches at its document position, so later children cannot win.
 *
 * Non-element children (comments, text) and children that are not directly-rendered element
 * types (descriptive elements, `defs`, `symbol`, unknown elements) are never selected.
 * Children failing non-language conditionals (`requiredExtensions`) are ineligible regardless
 * of language. `display` does not participate in selection, so a selected child with
 * `display: none` still wins and renders nothing.
 *
 * @param registry Document registry.
 * @param switchEntity The `<switch>` element, or its shadow instance.
 * @param context User languages, in priority order, and declared extensions.
 * @return The selected child entity, or `entt::null` if no child matches.
 */
Entity SelectSwitchChild(Registry& registry, Entity switchEntity,
                         const ConditionalProcessingContext& context);

}  // namespace donner::svg::components
