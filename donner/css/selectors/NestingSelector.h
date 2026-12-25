#pragma once
/// @file

#include <ostream>

#include "donner/base/element/ElementLike.h"
#include "donner/css/selectors/SelectorMatchOptions.h"

namespace donner::css {

/**
 * The CSS nesting selector (`&`), defined in CSS Nesting Module Level 1.
 *
 * Inside a nested style rule, \ref parser::StylesheetParser resolves `&` against the parent
 * rule's selector list (matching with the same behavior and specificity as `:is(<parent>)`).
 * Outside a nested style rule, `&` matches the same elements as `:scope` (the scope element if
 * provided, otherwise the document root element) with specificity `(0, 0, 0)`.
 */
struct NestingSelector {
  /// Returns true: `&` is a valid simple selector.
  bool isValid() const { return true; }

  /// Equality operator.
  bool operator==(const NestingSelector&) const = default;

  /**
   * Returns true if \p element matches `&` outside a nested style rule (equivalent to `:scope`).
   *
   * Implemented in Selector.h alongside \ref IsDocumentRootElement.
   *
   * @tparam T A type that fulfills the ElementLike concept.
   * @param element Element to check.
   * @param options Matching options, including any explicit scope element.
   */
  template <ElementLike T>
  bool matches(const T& element, const SelectorMatchOptions<T>& options) const;

  /// Ostream output operator, outputs `NestingSelector(&)`.
  friend std::ostream& operator<<(std::ostream& os, const NestingSelector&) {
    return os << "NestingSelector(&)";
  }
};

}  // namespace donner::css
