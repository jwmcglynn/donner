#pragma once
/// @file

#include "donner/base/element/ElementLike.h"  // IWYU pragma: keep, for ElementLike
#include "donner/base/element/ElementTraversalGenerators.h"
#include "donner/css/Specificity.h"
#include "donner/css/selectors/ComplexSelector.h"
#include "donner/css/selectors/SelectorMatchOptions.h"

namespace donner::css {

/**
 * A top-level Selector, which is a list of \ref ComplexSelector.
 *
 * This represents the prelude in front of any CSS rule, e.g. `div.foo > span#bar`, which would be
 * a single \ref ComplexSelector. For a comma-separated list, such as `div.foo > span#bar,
 * span#bar`, this would be a \ref Selector with two \ref ComplexSelector entries.
 */
struct Selector {
  /// Constructor.
  Selector();

  /// Destructor.
  ~Selector() noexcept;

  // Moveable and copyable.
  /// Move constructor.
  Selector(Selector&&) noexcept;
  /// Move assignment operator.
  Selector& operator=(Selector&&) noexcept;
  /// Copy constructor.
  Selector(const Selector&);
  /// Copy assignment operator.
  Selector& operator=(const Selector&);

  /// The list of \ref ComplexSelector entries that compose this selector.
  std::vector<ComplexSelector> entries;

  /**
   * Collect the attribute names referenced by every attribute selector in this selector.
   *
   * Recurses into functional pseudo-classes that carry their own selector list, such as `:is()`,
   * `:not()`, `:has()` and `:nth-child(An+B of S)`, so a nested `[attr]` is not missed.
   *
   * Namespaces are ignored: only the local name is collected, which over-approximates
   * `[ns|attr]` to `[attr]`. Callers use this to decide whether writing an attribute can change
   * selector matching, where over-approximating is the safe direction.
   *
   * @param outNames Receives each distinct local name found, appended to any existing contents.
   * @param outMatchesAnyName Set to true if a selector uses a wildcard local name, meaning any
   *   attribute write can change matching. No CSS syntax produces this today; it is a fail-safe.
   */
  void collectAttributeSelectorNames(std::vector<RcString>& outNames,
                                     bool& outMatchesAnyName) const;

  /**
   * Return true when matching this selector depends on where an element sits in the tree, rather
   * than on the element alone.
   *
   * A combinator makes matching depend on ancestors or siblings (`#layer rect`, `svg > rect`,
   * `rect + rect`), as does a leading combinator on a relative selector (`> div`). So do the
   * structural pseudo-classes (`:nth-child()`, `:first-child`, `:empty`, `:root`, `:scope`,
   * `:host`, `:has()`, `:focus-within`). Callers use this to decide whether moving an element can
   * change which rules match it, or which elements a rule matches.
   *
   * State pseudo-classes that inspect the element alone (`:hover`, `:focus`, `:visited`,
   * `:lang()`, `:checked`, ...) and pseudo-elements do not count, and `:is()`, `:not()` and
   * `:where()` are as positional as the selectors they contain. Any pseudo-class name this
   * implementation does not recognize counts as positional, so the answer fails closed.
   *
   * @return True when a move can change whether this selector matches.
   */
  bool dependsOnTreePosition() const;

  /**
   * Return true when matching this selector can change with an element's text content.
   *
   * `:empty` is the only supported pseudo-class that inspects text, so this finds it anywhere in
   * the selector, including inside functional pseudo-classes such as `:not()`, `:is()` and
   * `:has()`. Callers use this to decide whether a text edit can change which elements a rule
   * matches.
   *
   * @return True when a text edit can change whether this selector matches.
   */
  bool dependsOnTextContent() const;

  /**
   * Get the max specificity of all ComplexSelectors in the Selector.
   */
  Specificity::ABC maxSpecificity() const {
    Specificity::ABC result;
    for (const auto& entry : entries) {
      const Specificity::ABC entrySpecificity = entry.computeSpecificity();
      if (entrySpecificity > result) {
        result = entrySpecificity;
      }
    }

    return result;
  }

  /**
   * Match an element against a Selector.
   *
   * @tparam T A type that fulfills the ElementLike concept, to enable traversing the tree to
   * match the selector.
   * @param targetElement Element to match against.
   * @param options Options to control matching.
   * @returns true if any ComplexSelector in the Selector matches the given element.
   */
  template <ElementLike T>
  SelectorMatchResult matches(const T& targetElement, const SelectorMatchOptions<T>& options =
                                                          SelectorMatchOptions<T>()) const {
    SelectorTraversalBudget localBudget;
    SelectorMatchOptions<T> boundedOptions = options;
    if (boundedOptions.traversalBudget == nullptr) {
      boundedOptions.traversalBudget = &localBudget;
    }
    SelectorMatchResult bestMatch = SelectorMatchResult::None();
    for (const auto& entry : entries) {
      const SelectorMatchResult result = entry.matches(targetElement, boundedOptions);
      if (boundedOptions.traversalBudget->rejected()) {
        return SelectorMatchResult::None();
      }
      if (result && (!bestMatch || result.specificity > bestMatch.specificity)) {
        bestMatch = result;
      }
    }

    return bestMatch;
  }

  /// Ostream output operator for \ref Selector, prints a debug representation of the selector, e.g.
  /// `Selector(div, .class, #id)`.
  friend std::ostream& operator<<(std::ostream& os, const Selector& obj);
};

template <ElementLike T>
bool IsShadowRootElement(const T& element) {
  if constexpr (requires {
                  { element.isShadowTreeRoot() } -> std::same_as<bool>;
                }) {
    return element.isShadowTreeRoot();
  }
  return false;
}

template <ElementLike T>
bool IsDocumentRootElement(const T& element) {
  return !IsShadowRootElement(element) && !element.parentElement().has_value();
}

template <ElementLike T>
bool IsHyperlinkElement(const T& element) {
  if constexpr (requires {
                  { element.isLink() } -> std::same_as<bool>;
                }) {
    return element.isLink();
  }
  return element.tagName().name.equalsLowercase("a") &&
         (element.getAttribute(xml::XMLQualifiedNameRef("href")).has_value() ||
          element.getAttribute(xml::XMLQualifiedNameRef("xlink", "href")).has_value());
}

template <ElementLike T>
bool IsVisitedLinkElement(const T& element) {
  if (!IsHyperlinkElement(element)) {
    return false;
  }
  if constexpr (requires {
                  { element.isVisited() } -> std::same_as<bool>;
                }) {
    return element.isVisited();
  }
  return false;
}

template <ElementLike T>
bool IsFocusedElement(const T& element) {
  if constexpr (requires {
                  { element.isFocused() } -> std::same_as<bool>;
                }) {
    return element.isFocused();
  }
  return false;
}

inline bool EqualsAsciiIgnoreCase(std::string_view a, std::string_view b) {
  if (a.size() != b.size()) {
    return false;
  }
  for (std::size_t i = 0; i < a.size(); ++i) {
    const unsigned char ca = static_cast<unsigned char>(a[i]);
    const unsigned char cb = static_cast<unsigned char>(b[i]);
    const unsigned char la = (ca >= 'A' && ca <= 'Z') ? static_cast<unsigned char>(ca + 32) : ca;
    const unsigned char lb = (cb >= 'A' && cb <= 'Z') ? static_cast<unsigned char>(cb + 32) : cb;
    if (la != lb) {
      return false;
    }
  }
  return true;
}

inline std::string_view NextLanguageSubtag(std::string_view text, std::size_t& pos, bool& hasMore) {
  if (!hasMore) {
    return std::string_view();
  }
  const std::size_t dash = text.find('-', pos);
  if (dash == std::string_view::npos) {
    const std::string_view part = text.substr(pos);
    pos = text.size();
    hasMore = false;
    return part;
  }
  const std::string_view part = text.substr(pos, dash - pos);
  pos = dash + 1;
  return part;
}

inline bool AdvanceToMatchingSubtag(std::string_view tag, std::size_t& tPos, bool& tMore,
                                    std::string_view rangeSubtag) {
  while (tMore) {
    const std::string_view t = NextLanguageSubtag(tag, tPos, tMore);
    if (t.empty()) {
      return false;
    }
    if (EqualsAsciiIgnoreCase(rangeSubtag, t)) {
      return true;
    }
    if (t.size() == 1) {
      return false;
    }
  }
  return false;
}

/// RFC 4647 section 3.3.2 extended language range filtering used by Selectors Level 4 `:lang()`.
inline bool MatchesLanguageRange(std::string_view tag, std::string_view range) {
  if (tag.empty() || range.empty()) {
    return false;
  }
  std::size_t rPos = 0;
  std::size_t tPos = 0;
  bool rMore = true;
  bool tMore = true;

  const std::string_view r0 = NextLanguageSubtag(range, rPos, rMore);
  const std::string_view t0 = NextLanguageSubtag(tag, tPos, tMore);
  if (r0.empty() || t0.empty() || (r0 != "*" && !EqualsAsciiIgnoreCase(r0, t0))) {
    return false;
  }
  while (rMore) {
    const std::string_view r = NextLanguageSubtag(range, rPos, rMore);
    if (r.empty()) {
      return false;
    }
    if (r != "*" && !AdvanceToMatchingSubtag(tag, tPos, tMore, r)) {
      return false;
    }
  }
  return true;
}

/// Selectors Level 4 `:lang()` matcher: an empty range matches only untagged elements.
inline bool MatchesSelectorLanguageRange(std::string_view tag, std::string_view range) {
  return range.empty() ? tag.empty() : MatchesLanguageRange(tag, range);
}

template <ElementLike T>
std::optional<RcString> ResolveElementLanguage(const T& element,
                                               SelectorTraversalBudget* traversalBudget) {
  if constexpr (requires {
                  {
                    element.resolvedLanguage(traversalBudget)
                  } -> std::same_as<std::optional<RcString>>;
                }) {
    return element.resolvedLanguage(traversalBudget);
  }
  std::optional<T> current = element;
  while (current) {
    if (traversalBudget != nullptr && !traversalBudget->consume()) {
      return std::nullopt;
    }
    if (auto xmlLang = current->getAttribute(xml::XMLQualifiedNameRef("xml", "lang"))) {
      return xmlLang->empty() ? std::nullopt : xmlLang;
    }
    if (auto lang = current->getAttribute(xml::XMLQualifiedNameRef("lang"))) {
      return lang->empty() ? std::nullopt : lang;
    }
    current = current->parentElement();
  }
  return std::nullopt;
}

template <ElementLike T>
std::optional<PseudoClassSelector::PseudoMatchResult> PseudoClassSelector::matchesInteractiveState(
    const T& element, SelectorTraversalBudget* traversalBudget) const {
  if (ident.equalsLowercase("link")) {
    return IsHyperlinkElement(element) && !IsVisitedLinkElement(element);
  }
  if (ident.equalsLowercase("visited")) {
    return IsVisitedLinkElement(element);
  }
  if (ident.equalsLowercase("any-link")) {
    return IsHyperlinkElement(element);
  }
  if (ident.equalsLowercase("hover")) {
    if constexpr (requires {
                    { element.isHovered() } -> std::same_as<bool>;
                  }) {
      return element.isHovered();
    }
    return false;
  }
  if (ident.equalsLowercase("active")) {
    if constexpr (requires {
                    { element.isActive() } -> std::same_as<bool>;
                  }) {
      return element.isActive();
    }
    return false;
  }
  if (ident.equalsLowercase("focus")) {
    return IsFocusedElement(element);
  }
  if (ident.equalsLowercase("focus-visible")) {
    if constexpr (requires {
                    { element.isFocusVisible() } -> std::same_as<bool>;
                  }) {
      return element.isFocusVisible();
    }
    return false;
  }
  if (ident.equalsLowercase("focus-within")) {
    if constexpr (requires {
                    { element.isFocusWithin(traversalBudget) } -> std::same_as<bool>;
                  }) {
      return element.isFocusWithin(traversalBudget);
    } else if constexpr (requires {
                           { element.isFocusWithin() } -> std::same_as<bool>;
                         }) {
      return element.isFocusWithin();
    }
    return IsFocusedElement(element);
  }
  return std::nullopt;
}

template <ElementLike T>
bool NestingSelector::matches(const T& element, const SelectorMatchOptions<T>& options) const {
  return options.scopeElement ? element == *options.scopeElement : IsDocumentRootElement(element);
}

template <ElementLike T>
std::optional<PseudoClassSelector::PseudoMatchResult> PseudoClassSelector::matchesSimpleState(
    const T& element, const SelectorMatchOptions<T>& options) const {
  const SelectorTraversalNavigation<T> navigation(options.traversalBudget);
  if (ident.equalsLowercase("root")) {
    return IsDocumentRootElement(element);
  }
  if (ident.equalsLowercase("scope")) {
    const bool matched =
        options.scopeElement ? element == *options.scopeElement : IsDocumentRootElement(element);
    return PseudoMatchResult(matched, /* isPrimary */ false);
  }
  if (ident.equalsLowercase("empty")) {
    if constexpr (requires {
                    { element.isEmptyForSelector(options.traversalBudget) } -> std::same_as<bool>;
                  }) {
      return element.isEmptyForSelector(options.traversalBudget);
    }
    return !navigation.firstChild(element).has_value();
  }
  if (ident.equalsLowercase("first-child")) {
    return !navigation.previousSibling(element).has_value();
  }
  if (ident.equalsLowercase("last-child")) {
    return !navigation.nextSibling(element).has_value();
  }
  if (ident.equalsLowercase("only-child")) {
    return !navigation.previousSibling(element).has_value() &&
           !navigation.nextSibling(element).has_value();
  }
  if (ident.equalsLowercase("defined")) {
    return element.isKnownType();
  }
  return matchesInteractiveState(element, options.traversalBudget);
}

template <ElementLike T>
std::optional<PseudoClassSelector::PseudoMatchResult> PseudoClassSelector::matchesTypeState(
    const T& element, const SelectorMatchOptions<T>& options) const {
  if (ident.equalsLowercase("first-of-type")) {
    return isFirstOfType(element, makeElementTypeFilter(element), options.traversalBudget);
  }
  if (ident.equalsLowercase("last-of-type")) {
    return isLastOfType(element, makeElementTypeFilter(element), options.traversalBudget);
  }
  if (ident.equalsLowercase("only-of-type")) {
    const TypeSelector matchingType = makeElementTypeFilter(element);
    return isFirstOfType(element, matchingType, options.traversalBudget) &&
           isLastOfType(element, matchingType, options.traversalBudget);
  }
  return std::nullopt;
}

template <ElementLike T>
std::optional<PseudoClassSelector::PseudoMatchResult> PseudoClassSelector::matchesSelectorFunction(
    const T& element, const SelectorMatchOptions<T>& options) const {
  if (ident.equalsLowercase("not")) {
    if (!selector) {
      return PseudoMatchResult(false);
    }
    const SelectorMatchResult result = selector->matches(element, options);
    if (options.traversalBudget != nullptr && options.traversalBudget->rejected()) {
      return PseudoMatchResult(false);
    }
    return PseudoMatchResult(!result.matched);
  }
  if (ident.equalsLowercase("is") || ident.equalsLowercase("where")) {
    return selector ? PseudoMatchResult(selector->matches(element, options).matched)
                    : PseudoMatchResult(false);
  }
  if (!ident.equalsLowercase("has")) {
    return std::nullopt;
  }
  return matchesHasFunction(element, options);
}

template <ElementLike T>
PseudoClassSelector::PseudoMatchResult PseudoClassSelector::matchesHasFunction(
    const T& element, const SelectorMatchOptions<T>& options) const {
  if (!selector) {
    return PseudoMatchResult(false);
  }

  for (const ComplexSelector& relative : selector->entries) {
    if (relative.matchesRelativeToAnchor(element, options)) {
      return PseudoMatchResult(true);
    }
    if (options.traversalBudget != nullptr && options.traversalBudget->rejected()) {
      return PseudoMatchResult(false);
    }
  }
  return PseudoMatchResult(false);
}

template <ElementLike T>
PseudoClassSelector::PseudoMatchResult PseudoClassSelector::matchesNthFunction(
    const T& element, const SelectorMatchOptions<T>& options) const {
  if (!anbValueIfAnb || (!element.parentElement().has_value() && !IsShadowRootElement(element))) {
    return false;
  }
  if (ident.equalsLowercase("nth-child")) {
    return anbValueIfAnb->evaluate(
        getIndexAmongSiblings(element, /*fromEnd*/ false, selector, options));
  }
  if (ident.equalsLowercase("nth-last-child")) {
    return anbValueIfAnb->evaluate(
        getIndexAmongSiblings(element, /*fromEnd*/ true, selector, options));
  }
  const auto matchingType = std::make_optional<TypeSelector>(makeElementTypeFilter(element));
  if (ident.equalsLowercase("nth-of-type")) {
    return anbValueIfAnb->evaluate(
        getIndexAmongSiblings(element, /*fromEnd*/ false, matchingType, options));
  }
  if (ident.equalsLowercase("nth-last-of-type")) {
    return anbValueIfAnb->evaluate(
        getIndexAmongSiblings(element, /*fromEnd*/ true, matchingType, options));
  }
  return false;
}

template <ElementLike T>
PseudoClassSelector::PseudoMatchResult PseudoClassSelector::matchesLangFunction(
    const T& element, const SelectorMatchOptions<T>& options) const {
  if (langRanges.empty()) {
    return false;
  }
  const std::optional<RcString> resolved = ResolveElementLanguage(element, options.traversalBudget);
  if (options.traversalBudget != nullptr && options.traversalBudget->rejected()) {
    return false;
  }
  const std::string_view resolvedTag = resolved ? std::string_view(*resolved) : std::string_view();
  for (const RcString& range : langRanges) {
    if (options.traversalBudget != nullptr &&
        !options.traversalBudget->consumeTextBytes(resolvedTag.size() + range.size())) {
      return false;
    }
    if (MatchesSelectorLanguageRange(resolvedTag, range)) {
      return true;
    }
  }
  return false;
}

template <ElementLike T>
PseudoClassSelector::PseudoMatchResult PseudoClassSelector::matches(
    const T& element, const SelectorMatchOptions<T>& options) const {
  if (!argsIfFunction) {
    if (auto result = matchesSimpleState(element, options)) {
      return *result;
    }
    return matchesTypeState(element, options).value_or(PseudoMatchResult(false));
  }
  if (ident.equalsLowercase("lang")) {
    return matchesLangFunction(element, options);
  }
  if (auto result = matchesSelectorFunction(element, options)) {
    return *result;
  }
  return matchesNthFunction(element, options);
}

}  // namespace donner::css
