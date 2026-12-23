#pragma once
/// @file

#include "donner/base/RcString.h"

namespace donner::xml::components {

/**
 * Stores \ref XMLNode values (such as text contents).
 */
struct XMLValueComponent {
  RcString value;  ///< The text/value content of the XML node.
};

/// The element was removed from the source and its text was read back into the tree, so an element
/// without text nodes has no text.
struct TextReadFromSourceTag {};

}  // namespace donner::xml::components
