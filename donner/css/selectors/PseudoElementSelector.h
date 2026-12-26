#pragma once
/// @file

#include <vector>

#include "donner/base/RcString.h"
#include "donner/base/element/ElementLike.h"  // IWYU pragma: keep, for ElementLike
#include "donner/css/ComponentValue.h"
#include "donner/css/selectors/SelectorMatchOptions.h"

namespace donner::css {

/**
 * Selectors which start with two colons are called pseudo-elements, e.g. '::before'. They are used
 * to represent elements which are not directly present in the document tree.
 *
 * See https://www.w3.org/TR/selectors-4/#pseudo-elements for the full definition.
 *
 * Pseudo-elements are listed in the CSS Pseudo-Elements Module Level 4 spec:
 * https://www.w3.org/TR/css-pseudo-4/
 *
 * For SVG, there are no supported pseudo-elements, however pseudo-classes are supported.
 */
struct PseudoElementSelector {
  RcString ident;  //!< The identifier of the pseudo-element.

  /// The arguments to the function, if this is a function.
  std::optional<std::vector<ComponentValue>> argsIfFunction;

  /**
   * Create a PseudoElementSelector with the given identifier.
   *
   * @param ident The identifier of the pseudo-element.
   */
  explicit PseudoElementSelector(const RcString& ident) : ident(ident) {}

  /// Destructor.
  ~PseudoElementSelector() noexcept = default;

  // Moveable and copyable.
  /// Move constructor.
  PseudoElementSelector(PseudoElementSelector&&) = default;
  /// Move assignment operator.
  PseudoElementSelector& operator=(PseudoElementSelector&&) = default;
  /// Copy constructor.
  PseudoElementSelector(const PseudoElementSelector&) = default;
  /// Copy assignment operator.
  PseudoElementSelector& operator=(const PseudoElementSelector&) = default;

  /**
   * Returns the supported pseudo-element kind, or \ref PseudoElementKind::None if unsupported.
   */
  PseudoElementKind kind() const {
    if (argsIfFunction.has_value()) {
      return PseudoElementKind::None;
    }
    if (ident.equalsLowercase("first-line")) {
      return PseudoElementKind::FirstLine;
    }
    if (ident.equalsLowercase("first-letter")) {
      return PseudoElementKind::FirstLetter;
    }
    return PseudoElementKind::None;
  }

  /**
   * Returns true if this selector is valid and supported by this implementation.
   *
   * @see https://www.w3.org/TR/selectors-4/#invalid
   */
  bool isValid() const { return kind() != PseudoElementKind::None; }

  /**
   * Returns true if the provided element matches this selector for the requested pseudo-element.
   *
   * @param element The element to check.
   * @param options Matching options carrying the requested pseudo-element kind.
   */
  template <ElementLike T>
  bool matches(const T& element, const SelectorMatchOptions<T>& options) const {
    (void)element;
    const PseudoElementKind pseudoKind = kind();
    return pseudoKind != PseudoElementKind::None && options.pseudoElement == pseudoKind;
  }

  /**
   * Returns false when matched without pseudo-element options (ordinary element matching).
   *
   * @param element The element to check.
   */
  template <ElementLike T>
  bool matches(const T& element) const {
    (void)element;
    return false;
  }

  /// Ostream output operator for \ref PseudoElementSelector, outputs a debug string e.g.
  /// `PseudoElementSelector(first-line)`.
  friend std::ostream& operator<<(std::ostream& os, const PseudoElementSelector& obj) {
    os << "PseudoElementSelector(" << obj.ident;
    if (obj.argsIfFunction.has_value()) {
      os << " args[";
      for (auto& arg : obj.argsIfFunction.value()) {
        os << arg << ", ";
      }
      os << "]";
    }
    os << ")";
    return os;
  }
};

}  // namespace donner::css
