#pragma once
/// @file

#include "donner/base/xml/XMLNodeType.h"

namespace donner::xml::components {

/// Authored XML node kind, including retained raw text nodes.
struct XMLNodeTypeComponent {
  explicit XMLNodeTypeComponent(XMLNodeType type) : type_(type) {}

  XMLNodeType type() const { return type_; }

private:
  XMLNodeType type_;
};

}  // namespace donner::xml::components
