#pragma once
/// @file

#include <concepts>
#include <optional>

#include "donner/base/RcString.h"
#include "donner/base/SmallVector.h"
#include "donner/base/xml/XMLQualifiedName.h"

namespace donner {

/**
 * Concept for types that can be matched against a selector, such as a \ref donner::svg::SVGElement.
 *
 * The type must support tree traversal operations, such as `parentElement()` and
 * `previousSibling()`, and type and class information to match against the respective selectors.
 * Adapters with non-element children may provide `isEmptyForSelector(budget)` so `:empty`
 * can inspect text nodes while charging the shared selector traversal budget. Element-only
 * adapters need no additional hook.
 */
template <typename T>
concept ElementLike =
    requires(const T t, const T otherT, const xml::XMLQualifiedNameRef attribName) {
      { t.operator==(otherT) } -> std::same_as<bool>;
      { t.parentElement() } -> std::same_as<std::optional<T>>;
      { t.firstChild() } -> std::same_as<std::optional<T>>;
      { t.lastChild() } -> std::same_as<std::optional<T>>;
      { t.previousSibling() } -> std::same_as<std::optional<T>>;
      { t.nextSibling() } -> std::same_as<std::optional<T>>;
      { t.tagName() } -> std::convertible_to<xml::XMLQualifiedNameRef>;
      { t.isKnownType() } -> std::same_as<bool>;
      { t.id() } -> std::same_as<RcString>;
      { t.className() } -> std::same_as<RcString>;
      { t.getAttribute(attribName) } -> std::same_as<std::optional<RcString>>;
      {
        t.findMatchingAttributes(attribName)
      } -> std::same_as<SmallVector<xml::XMLQualifiedNameRef, 1>>;
    };

/// Optional hook for elements that can report their resolved XML namespace URI.
template <typename T>
concept HasElementNamespaceUri = requires(const T& element) {
  { element.namespaceUri() } -> std::convertible_to<std::optional<RcString>>;
};

/// Optional hook for elements that can report the resolved XML namespace URI of an attribute.
template <typename T>
concept HasAttributeNamespaceUri =
    requires(const T& element, const xml::XMLQualifiedNameRef& attribName) {
      { element.attributeNamespaceUri(attribName) } -> std::convertible_to<std::optional<RcString>>;
    };

}  // namespace donner
