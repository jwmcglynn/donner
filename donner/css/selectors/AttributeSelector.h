#pragma once
/// @file

#include <algorithm>
#include <atomic>
#include <cassert>
#include <cstddef>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

#include "donner/base/Utils.h"
#include "donner/base/element/ElementLike.h"
#include "donner/css/WqName.h"
#include "donner/css/selectors/SelectorMatchOptions.h"

namespace donner::css {

/**
 * For attribute selectors, different match modes are available, which are specified by this enum.
 *
 * See https://www.w3.org/TR/selectors-4/#attribute-selectors for the full definition.
 *
 * These are used within square brackets on the selector list, such as `a[href^="https://"]` or
 * `h1[title]`, and AttrMatcher represents the separator between the attribute name and string,
 * such as `^=` or `=`.
 */
enum class AttrMatcher {
  Includes,     ///< "~=", matches if the attribute value is a whitespace-separated list of values,
                ///< and one of them exactly matches the matcher value.
  DashMatch,    ///< "|=", matches if the attribute value either exactly matches, or begins with the
                ///< value immediately followed by a dash ("-").
  PrefixMatch,  ///< "^=", matches if the attribute value begins with the non-empty matcher value.
  SuffixMatch,  ///< "$=", matches if the attribute value ends with the non-empty matcher value.
  SubstringMatch,  ///< "*=", matches if the attribute value contains the non-empty matcher value.
  Eq,              ///< "=", matches if the attribute value exactly matches the matcher value.
};

/// Ostream output operator.
inline std::ostream& operator<<(std::ostream& os, AttrMatcher matcher) {
  switch (matcher) {
    case AttrMatcher::Includes: return os << "Includes(~=)";
    case AttrMatcher::DashMatch: return os << "DashMatch(|=)";
    case AttrMatcher::PrefixMatch: return os << "PrefixMatch(^=)";
    case AttrMatcher::SuffixMatch: return os << "SuffixMatch($=)";
    case AttrMatcher::SubstringMatch: return os << "SubstringMatch(*=)";
    case AttrMatcher::Eq: return os << "Eq(=)";
  }

  UTILS_UNREACHABLE();
}

namespace details {

/// Locale-independent ASCII lowercase fold used by case-insensitive attribute matchers.
constexpr char ToLowerAscii(char ch) {
  return (ch >= 'A' && ch <= 'Z') ? static_cast<char>(ch - 'A' + 'a') : ch;
}

inline constinit std::atomic<std::size_t> gSubstringPrefixTableBuilds{0};

/// Returns the cumulative number of substring prefix tables built in this process.
inline std::size_t SubstringPrefixTableBuildsForTesting() {
  return gSubstringPrefixTableBuilds.load(std::memory_order_relaxed);
}

/// Knuth-Morris-Pratt failure table for \p needle, comparing characters after \p fold.
template <typename Fold>
std::vector<std::size_t> BuildSubstringPrefixTable(std::string_view needle, Fold fold) {
  gSubstringPrefixTableBuilds.fetch_add(1, std::memory_order_relaxed);
  std::vector<std::size_t> lps(needle.size(), 0);
  std::size_t matched = 0;
  for (std::size_t i = 1; i < needle.size(); ++i) {
    const char ch = fold(needle[i]);
    while (matched > 0 && fold(needle[matched]) != ch) {
      matched = lps[matched - 1];
    }
    if (fold(needle[matched]) == ch) {
      ++matched;
    }
    lps[i] = matched;
  }
  return lps;
}

/**
 * Substring search using a prebuilt Knuth-Morris-Pratt \p prefixTable for \p needle with the same
 * character \p fold. Performs no heap allocation and runs in time linear in both lengths.
 *
 * @param haystack Candidate attribute value to inspect.
 * @param needle Substring pattern to find.
 * @param prefixTable Failure table built for \p needle under \p fold.
 * @param fold Per-character normalization function.
 */
template <typename Fold>
bool ContainsLinear(std::string_view haystack, std::string_view needle,
                    std::span<const std::size_t> prefixTable, Fold fold) {
  assert(prefixTable.size() == needle.size() && "Prefix table size must match needle length");
  if (needle.empty()) {
    return true;
  }
  if (needle.size() > haystack.size()) {
    return false;
  }
  std::size_t matched = 0;
  for (const char raw : haystack) {
    const char ch = fold(raw);
    while (matched > 0 && fold(needle[matched]) != ch) {
      matched = prefixTable[matched - 1];
    }
    if (fold(needle[matched]) == ch) {
      ++matched;
      if (matched == needle.size()) {
        return true;
      }
    }
  }
  return false;
}

/// Substring search whose work is linear in both lengths for every input, so the text bytes
/// charged for an attribute substring match bound it. `std::string_view::find` can be quadratic in
/// common standard library implementations for a repetitive haystack and a needle that almost
/// matches at every offset. Characters are compared after \p fold, which is applied a bounded
/// number of times per input character.
template <typename Fold>
bool ContainsLinear(std::string_view haystack, std::string_view needle, Fold fold) {
  if (needle.empty()) {
    return true;
  }
  if (needle.size() > haystack.size()) {
    return false;
  }
  const std::vector<std::size_t> lps = BuildSubstringPrefixTable(needle, fold);
  return ContainsLinear(haystack, needle, std::span<const std::size_t>(lps), fold);
}

/**
 * Immutable prebuilt Knuth-Morris-Pratt search table shared across copies of a parsed substring
 * \ref AttributeSelector::Matcher.
 */
struct PreparedSubstringSearch {
  RcString needle;                       ///< Pattern the prefix table was built from.
  bool caseInsensitive = false;          ///< Case-folding mode used to build \ref prefixTable.
  std::vector<std::size_t> prefixTable;  ///< Knuth-Morris-Pratt failure table for \ref needle.

  /**
   * Returns true when this prepared table matches \p currentNeedle and \p currentCaseInsensitive.
   *
   * @param currentNeedle Current matcher value on the selector.
   * @param currentCaseInsensitive Current case-insensitivity flag on the selector.
   */
  bool matches(const RcString& currentNeedle, bool currentCaseInsensitive) const {
    if (caseInsensitive != currentCaseInsensitive || needle.size() != currentNeedle.size()) {
      return false;
    }
    return needle.data() == currentNeedle.data() || needle == currentNeedle;
  }
};

}  // namespace details

/**
 * Selectors which match against element attributes, such as `a[href^="https://"]` or `h1[title]`.
 *
 * See https://www.w3.org/TR/selectors-4/#attribute-selectors for the full definition.
 *
 * Attribute selectors start with a square bracket, specify an attribute name, and an optional
 * Matcher condition to allow matching against the attribute contents.
 */
struct AttributeSelector {
  /**
   * Matcher condition for an attribute selector.
   *
   * This is set when the selector includes a match operator, such as `^=` or `=`, and includes a
   * string and an optional case-insensitive flag.
   *
   * For a standard case-sensitive matcher, this appears in the source as:
   * ```
   * [attr="value"]
   * ```
   *
   * For a case-insensitive matcher, an "i" suffix is added:
   * ```
   * [attr="value" i]
   * ```
   */
  struct Matcher {
    AttrMatcher op;                ///< The match operator.
    RcString value;                ///< The value to match against.
    bool caseInsensitive = false;  ///< Whether to match case-insensitively.
    std::shared_ptr<const details::PreparedSubstringSearch>
        preparedSubstring;  ///< Optional prebuilt search table for non-empty `SubstringMatch`.

    /// Prebuild or clear \ref preparedSubstring to match \ref op, \ref value, and
    /// \ref caseInsensitive.
    void prepare() {
      if (op == AttrMatcher::SubstringMatch && !value.empty()) {
        std::vector<std::size_t> table =
            caseInsensitive ? details::BuildSubstringPrefixTable(value, details::ToLowerAscii)
                            : details::BuildSubstringPrefixTable(value, [](char ch) { return ch; });
        preparedSubstring = std::make_shared<const details::PreparedSubstringSearch>(
            details::PreparedSubstringSearch{value, caseInsensitive, std::move(table)});
      } else {
        preparedSubstring.reset();
      }
    }
  };

  WqName name;                     ///< Attribute name.
  std::optional<Matcher> matcher;  ///< Optional matcher condition. If this is not specified, the
                                   ///< attribute existing is sufficient for a match.
  std::optional<RcString> namespaceUri;  ///< Resolved namespace URI from a stylesheet `@namespace`
                                         ///< rule for prefixed attribute selectors.

  /**
   * Create an AttributeSelector with the given name.
   *
   * @param name The attribute name.
   */
  explicit AttributeSelector(WqName name) : name(std::move(name)) {}

  /// Destructor.
  ~AttributeSelector() noexcept = default;

  // Moveable and copyable.
  /// Move constructor.
  AttributeSelector(AttributeSelector&&) noexcept = default;
  /// Move assignment operator.
  AttributeSelector& operator=(AttributeSelector&&) noexcept = default;
  /// Copy constructor.
  AttributeSelector(const AttributeSelector&) noexcept = default;
  /// Copy assignment operator.
  AttributeSelector& operator=(const AttributeSelector&) noexcept = default;

  /// Returns true if this is a valid selector.
  bool isValid() const { return true; }

  /**
   * Returns true if the provided element matches this selector.
   *
   * @param element The element to check.
   * @param traversalBudget Optional shared selector-work budget for bounded text inspection.
   */
  template <ElementLike T>
  bool matches(const T& element, SelectorTraversalBudget* traversalBudget = nullptr) const {
    if (matcher && isNeverMatchingSubstringOp(*matcher)) {
      return false;
    }

    if (namespaceUri.has_value()) {
      return matchesNamespaceUriAttribute(element, traversalBudget);
    }

    if (name.name.namespacePrefix == "*") {
      return matchesWildcardAttribute(element, traversalBudget);
    }

    const std::optional<RcString> maybeValue = element.getAttribute(name.name);
    if (!maybeValue) {
      return false;
    }

    // If there's no additional condition, the attribute existing constitutes a match.
    return !matcher || valueMatches(matcher.value(), maybeValue.value(), traversalBudget);
  }

  /// Ostream output operator, which outputs a debug string, e.g.
  /// `AttributeSelector(name Eq(=) value)`
  friend std::ostream& operator<<(std::ostream& os, const AttributeSelector& obj) {
    os << "AttributeSelector(" << obj.name;
    if (obj.matcher) {
      os << " " << obj.matcher->op << " " << obj.matcher->value;
      if (obj.matcher->caseInsensitive) {
        os << " (case-insensitive)";
      }
    }
    os << ")";
    return os;
  }

private:
  template <ElementLike T>
  bool attributeMatchesNamespaceUri(const T& element,
                                    const xml::XMLQualifiedNameRef& attributeName) const {
    if (attributeName.name != name.name.name) {
      return false;
    }
    if (namespaceUri->empty()) {
      return attributeName.namespacePrefix.empty();
    }
    if (attributeName.namespacePrefix.empty()) {
      return false;
    }
    if constexpr (HasAttributeNamespaceUri<T>) {
      return element.attributeNamespaceUri(attributeName) == namespaceUri;
    } else {
      return false;
    }
  }

  template <ElementLike T>
  bool matchesNamespaceUriAttribute(const T& element,
                                    SelectorTraversalBudget* traversalBudget) const {
    const SmallVector<xml::XMLQualifiedNameRef, 1> attributes =
        element.findMatchingAttributes(xml::XMLQualifiedNameRef("*", name.name.name));

    for (const auto& attributeName : attributes) {
      if (traversalBudget != nullptr && !traversalBudget->consume()) {
        return false;
      }
      if (!attributeMatchesNamespaceUri(element, attributeName)) {
        continue;
      }
      const std::optional<RcString> maybeValue = element.getAttribute(attributeName);
      assert(maybeValue.has_value() && "Element should exist from findMatchingAttributes");

      if (!matcher || valueMatches(matcher.value(), maybeValue.value(), traversalBudget)) {
        return true;
      }
      if (traversalBudget != nullptr && traversalBudget->rejected()) {
        return false;
      }
    }

    return false;
  }

  template <ElementLike T>
  bool matchesWildcardAttribute(const T& element, SelectorTraversalBudget* traversalBudget) const {
    const SmallVector<xml::XMLQualifiedNameRef, 1> attributes =
        element.findMatchingAttributes(name.name);

    for (const auto& attributeName : attributes) {
      if (traversalBudget != nullptr && !traversalBudget->consume()) {
        return false;
      }
      const std::optional<RcString> maybeValue = element.getAttribute(attributeName);
      assert(maybeValue.has_value() && "Element should exist from findMatchingAttributes");

      // If there's no additional condition, the attribute existing constitutes a match.
      if (!matcher || valueMatches(matcher.value(), maybeValue.value(), traversalBudget)) {
        return true;
      }
      if (traversalBudget != nullptr && traversalBudget->rejected()) {
        return false;
      }
    }

    return false;
  }

  static bool tokenEquals(std::string_view token, const Matcher& m) {
    return m.caseInsensitive ? StringUtils::Equals<StringComparison::IgnoreCase>(token, m.value)
                             : token == m.value;
  }

  static bool includesMatches(const Matcher& m, const RcString& value,
                              SelectorTraversalBudget* traversalBudget) {
    return details::MatchesWhitespaceTokenBudgeted(
        std::string_view(value), traversalBudget,
        [&m](std::string_view token) { return tokenEquals(token, m); });
  }

  static bool dashMatches(const Matcher& m, const RcString& value,
                          SelectorTraversalBudget* traversalBudget) {
    if (value.size() < m.value.size()) {
      return false;
    }
    if (traversalBudget != nullptr &&
        !traversalBudget->consumeTextBytes(std::min(value.size(), m.value.size() + 1))) {
      return false;
    }
    if (m.caseInsensitive) {
      return value.equalsIgnoreCase(m.value) ||
             StringUtils::StartsWith<StringComparison::IgnoreCase>(value, m.value + "-");
    }
    return value == m.value || StringUtils::StartsWith(value, m.value + "-");
  }

  static bool isNeverMatchingSubstringOp(const Matcher& m) {
    return m.value.empty() &&
           (m.op == AttrMatcher::PrefixMatch || m.op == AttrMatcher::SuffixMatch ||
            m.op == AttrMatcher::SubstringMatch);
  }

  static bool prefixMatches(const Matcher& m, const RcString& value,
                            SelectorTraversalBudget* traversalBudget) {
    if (m.value.empty() || value.size() < m.value.size() ||
        (traversalBudget != nullptr && !traversalBudget->consumeTextBytes(m.value.size()))) {
      return false;
    }
    return m.caseInsensitive ? StringUtils::StartsWith<StringComparison::IgnoreCase>(value, m.value)
                             : StringUtils::StartsWith(value, m.value);
  }

  static bool suffixMatches(const Matcher& m, const RcString& value,
                            SelectorTraversalBudget* traversalBudget) {
    if (m.value.empty() || value.size() < m.value.size() ||
        (traversalBudget != nullptr && !traversalBudget->consumeTextBytes(m.value.size()))) {
      return false;
    }
    return m.caseInsensitive ? StringUtils::EndsWith<StringComparison::IgnoreCase>(value, m.value)
                             : StringUtils::EndsWith(value, m.value);
  }

  static bool substringMatches(const Matcher& m, const RcString& value,
                               SelectorTraversalBudget* traversalBudget) {
    if (m.value.empty() || m.value.size() > value.size() ||
        (traversalBudget != nullptr &&
         !traversalBudget->consumeTextBytes(value.size() + m.value.size()))) {
      return false;
    }
    if (m.preparedSubstring && m.preparedSubstring->matches(m.value, m.caseInsensitive)) {
      const std::span<const std::size_t> table(m.preparedSubstring->prefixTable);
      if (m.caseInsensitive) {
        return details::ContainsLinear(value, m.value, table, details::ToLowerAscii);
      }
      return details::ContainsLinear(value, m.value, table, [](char ch) { return ch; });
    }
    if (m.caseInsensitive) {
      return details::ContainsLinear(value, m.value, details::ToLowerAscii);
    }
    return details::ContainsLinear(value, m.value, [](char ch) { return ch; });
  }

  static bool eqMatches(const Matcher& m, const RcString& value,
                        SelectorTraversalBudget* traversalBudget) {
    if (value.size() != m.value.size() ||
        (traversalBudget != nullptr && !traversalBudget->consumeTextBytes(value.size()))) {
      return false;
    }
    return m.caseInsensitive ? value.equalsIgnoreCase(m.value) : value == m.value;
  }

  /**
   * Returns true if the provided attribute value matches the given matcher.
   *
   * @param m The attribute matcher, which includes the operator and value to match against.
   * @param value Current attribute value to check.
   * @param traversalBudget Optional shared selector-work budget for bounded text inspection.
   */
  static bool valueMatches(const Matcher& m, const RcString& value,
                           SelectorTraversalBudget* traversalBudget = nullptr) {
    switch (m.op) {
      case AttrMatcher::Includes: return includesMatches(m, value, traversalBudget);
      case AttrMatcher::DashMatch: return dashMatches(m, value, traversalBudget);
      case AttrMatcher::PrefixMatch: return prefixMatches(m, value, traversalBudget);
      case AttrMatcher::SuffixMatch: return suffixMatches(m, value, traversalBudget);
      case AttrMatcher::SubstringMatch: return substringMatches(m, value, traversalBudget);
      case AttrMatcher::Eq: return eqMatches(m, value, traversalBudget);
    }

    return false;
  }
};

}  // namespace donner::css
