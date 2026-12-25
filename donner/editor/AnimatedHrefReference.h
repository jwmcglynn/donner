#pragma once
/// @file
/// Finds the elements that an animation of `href` names in its values.

#include <cstddef>
#include <functional>
#include <string>
#include <string_view>

#include "donner/base/xml/XMLNode.h"
#include "donner/base/xml/XMLQualifiedName.h"

namespace donner::editor {

/// A same-document reference in a value of an animation of `href`.
struct AnimatedHrefReference {
  std::string_view id;    ///< Id that the URL names. Valid only during the callback.
  std::size_t start = 0;  ///< Offset of the URL in the decoded attribute value.
  std::size_t end = 0;    ///< Offset after the URL in the decoded attribute value.
};

/// Whether \p name holds references: `values`, `from`, `to` or `by` of an \ref xml_animate, or `to`
/// of an \ref xml_set, whose `attributeName` is `href` or `xlink:href`. For any other
/// `attributeName`, a value such as `#abc` is not a reference.
/// @param element Element that has the attribute.
/// @param name Attribute to test.
bool IsAnimatedHrefAttribute(const xml::XMLNode& element, const xml::XMLQualifiedNameRef& name);

/// Visit the same-document references in the value of an attribute that
/// \ref IsAnimatedHrefAttribute accepts, in order. The visitor returns false to stop.
/// @param name Attribute that holds \p value; the entries of `values` are separated by `;`.
/// @param value Decoded attribute value.
/// @param visit Callback for each reference.
/// @return False if the visitor stopped the walk.
bool VisitAnimatedHrefReferences(const xml::XMLQualifiedNameRef& name, std::string_view value,
                                 const std::function<bool(const AnimatedHrefReference&)>& visit);

/// Visit each id once that \ref VisitAnimatedHrefReferences finds in \p value, at its first
/// reference. A track that shows a drawing at several keys refers to it once.
/// @param name Attribute that holds \p value.
/// @param value Decoded attribute value.
/// @param visit Callback for each id. It returns false to stop.
/// @return False if the visitor stopped the walk.
bool VisitAnimatedHrefTargets(const xml::XMLQualifiedNameRef& name, std::string_view value,
                              const std::function<bool(const AnimatedHrefReference&)>& visit);

/// \p url as an entry of a `values` list, with each `;` as `%3B`. The result names the same
/// element.
std::string AnimatedHrefListEntry(std::string_view url);

/// Reference to the element with \p id, for the attribute \p name of an animation of `href`.
std::string AnimatedHrefForId(const xml::XMLQualifiedNameRef& name, std::string_view id);

}  // namespace donner::editor
