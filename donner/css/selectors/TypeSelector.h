#pragma once
/// @file

#include <cstdint>
#include <optional>

#include "donner/base/element/ElementLike.h"
#include "donner/base/xml/XMLQualifiedName.h"

namespace donner::css {

/// How a \ref TypeSelector matches element namespaces.
enum class TypeNamespaceMatch : std::uint8_t {
  Unprefixed,  ///< No `|` written: matches the default `@namespace`, or any namespace if none is
               ///< declared.
  Any,         ///< `*|`: matches any namespace, including no namespace.
  None,        ///< `|`: matches only elements in no namespace.
  Prefixed,    ///< `ns|`: matches the namespace bound to `ns` by `@namespace`.
};

/**
 * Selector which matches the element type, e.g. `div` or `circle`.  The selector may also include a
 * namespace, or be a universal selector.
 *
 * In the CSS source, this is represented by either a standalone type, or namespace and type
 * separated by a pipe (`|`). Either the namespace or the type may be a wildcard (`*`).
 * - `type`
 * - `*`
 * - `ns|type`
 * - `ns|*`
 * - `*|type`
 * - `|type`
 *
 * TypeSelector represents the parsed representation, if no namespace is provided it will be an
 * empty string.
 */
struct TypeSelector {
  /**
   * Selector matcher itself, which may contain wildcards.
   *
   * In this context, the members have the following meanings:
   * - \ref donner::xml::XMLQualifiedName::namespacePrefix The namespace matcher of the selector,
   *   the wildcard namespace (`*`), or empty if no namespace is specified.
   * - \ref donner::xml::XMLQualifiedName::name The name matcher of the selector, or `*` if the
   *   selector is a universal selector.
   */
  xml::XMLQualifiedName matcher;

  /// Namespace-matching mode distinguishing unprefixed `E` from explicit no-namespace `|E`.
  TypeNamespaceMatch namespaceMatch = TypeNamespaceMatch::Unprefixed;

  /// Resolved namespace URI from a stylesheet's `@namespace` rules (empty string for no namespace),
  /// or `std::nullopt` when matching without a stylesheet namespace binding.
  std::optional<RcString> namespaceUri;

  /// Derive the default \ref TypeNamespaceMatch from a qualified name's prefix.
  static TypeNamespaceMatch DeriveNamespaceMatch(std::string_view namespacePrefix) {
    if (namespacePrefix == "*") {
      return TypeNamespaceMatch::Any;
    }
    return namespacePrefix.empty() ? TypeNamespaceMatch::Unprefixed : TypeNamespaceMatch::Prefixed;
  }

  /**
   * Create a TypeSelector with the given namespace and name.
   *
   * @param matcher Selector matcher, which may be a wildcard. If the namespace is "*", it will
   * match every namespaces. If the name is "*", it will match every attribute in its namespace.
   */
  TypeSelector(xml::XMLQualifiedName&& matcher)
      : matcher(std::move(matcher)),
        namespaceMatch(DeriveNamespaceMatch(this->matcher.namespacePrefix)) {}

  /**
   * Create a TypeSelector with the given namespace and name and explicit namespace-matching mode.
   *
   * @param matcher Selector matcher, which may be a wildcard.
   * @param namespaceMatch Explicit namespace-matching mode.
   */
  TypeSelector(xml::XMLQualifiedName&& matcher, TypeNamespaceMatch namespaceMatch)
      : matcher(std::move(matcher)), namespaceMatch(namespaceMatch) {}

  /**
   * Create a TypeSelector with the given namespace and name.
   *
   * @param matcher Selector matcher, which may be a wildcard. If the namespace is "*", it will
   * match every namespaces. If the name is "*", it will match every attribute in its namespace.
   */
  TypeSelector(const xml::XMLQualifiedNameRef& matcher)
      : matcher(RcString(matcher.namespacePrefix), RcString(matcher.name)),
        namespaceMatch(DeriveNamespaceMatch(matcher.namespacePrefix)) {}

  /// Destructor.
  ~TypeSelector() noexcept = default;

  // Moveable and copyable.
  /// Move constructor.
  TypeSelector(TypeSelector&&) = default;
  /// Move assignment operator.
  TypeSelector& operator=(TypeSelector&&) = default;
  /// Copy constructor.
  TypeSelector(const TypeSelector&) = default;
  /// Copy assignment operator.
  TypeSelector& operator=(const TypeSelector&) = default;

  /// Returns true if this is a universal selector.
  bool isUniversal() const { return matcher.name == "*"; }

  /// Returns true if this is a valid selector.
  bool isValid() const {
    // TODO(jwmcglynn): Error out if the namespace has not been registered.
    return true;
  }

  /**
   * Returns true if the provided element matches this selector.
   *
   * @param element The element to check.
   */
  template <ElementLike T>
  bool matches(const T& element) const {
    const xml::XMLQualifiedName elementName(element.tagName());

    // Match namespace.
    const bool namespaceMatched = [&]() {
      if (namespaceUri.has_value()) {
        if constexpr (HasElementNamespaceUri<T>) {
          return element.namespaceUri().value_or(RcString("")) == *namespaceUri;
        } else {
          return elementName.namespacePrefix == *namespaceUri;
        }
      }

      switch (namespaceMatch) {
        case TypeNamespaceMatch::Any:
        case TypeNamespaceMatch::Unprefixed: return true;
        case TypeNamespaceMatch::None:
          if constexpr (HasElementNamespaceUri<T>) {
            const std::optional<RcString> elemUri = element.namespaceUri();
            return !elemUri.has_value() || elemUri->empty();
          } else {
            return elementName.namespacePrefix.empty();
          }
        case TypeNamespaceMatch::Prefixed:
          return matcher.namespacePrefix.equalsIgnoreCase(elementName.namespacePrefix);
      }
      UTILS_UNREACHABLE();
    }();
    if (!namespaceMatched) {
      return false;
    }

    // Match type name.
    if (isUniversal()) {
      return true;
    }

    return matcher.name.equalsIgnoreCase(elementName.name);
  }

  /// Ostream output operator for \ref TypeSelector, outputs a debug string e.g.
  /// `TypeSelector(div)`.
  friend std::ostream& operator<<(std::ostream& os, const TypeSelector& obj) {
    os << "TypeSelector(";
    if (obj.namespaceMatch == TypeNamespaceMatch::None) {
      os << "|";
    }
    return os << obj.matcher.printCssSyntax() << ")";
  }
};

}  // namespace donner::css
