#pragma once
/// @file

#include "donner/base/RcString.h"
#include "donner/base/element/ElementLike.h"  // IWYU pragma: keep, for ElementLike
#include "donner/css/selectors/SelectorMatchOptions.h"

namespace donner::css {

/**
 * Selector which match the element's `class` attribute, for example `.foo` matches an element with
 * class `foo`.
 *
 * See https://www.w3.org/TR/selectors-4/#class-html for the full definition.
 */
struct ClassSelector {
  RcString name;  ///< The class to match, without the leading `.`.

  /**
   * Create a ClassSelector with the given name.
   *
   * @param name The class to match, without the leading `.`.
   */
  explicit ClassSelector(const RcString& name) : name(name) {}

  /// Destructor.
  ~ClassSelector() noexcept = default;

  // Moveable and copyable.
  /// Move constructor.
  ClassSelector(ClassSelector&&) = default;
  /// Move assignment operator.
  ClassSelector& operator=(ClassSelector&&) = default;
  /// Copy constructor.
  ClassSelector(const ClassSelector&) = default;
  /// Copy assignment operator.
  ClassSelector& operator=(const ClassSelector&) = default;

  /// Returns true if this is a valid selector.
  bool isValid() const { return true; }

  /**
   * Returns true if the provided element matches this selector, based on if the element's `class`
   * attribute's whitespace-separated list of classes exactly contains this selector's name.
   *
   * Comparison is case-sensitive.
   *
   * @param element The element to check.
   * @param traversalBudget Optional shared selector-work budget for bounded text inspection.
   */
  template <ElementLike T>
  bool matches(const T& element, SelectorTraversalBudget* traversalBudget = nullptr) const {
    // Matching is equivalent to `[class=~name]`.
    const RcString className = element.className();
    return details::MatchesWhitespaceTokenBudgeted(
        std::string_view(className), traversalBudget,
        [this](std::string_view token) { return token == name; });
  }

  /// Ostream output operator.
  friend std::ostream& operator<<(std::ostream& os, const ClassSelector& obj) {
    os << "ClassSelector(" << obj.name << ")";
    return os;
  }
};

}  // namespace donner::css
