#pragma once
/// @file

#include <cstdint>
#include <ostream>

namespace donner::xml {

/// Authored XML node kind shared between \ref XMLNode, \ref XMLNodeTypeComponent, and the writer.
enum class XMLNodeType : uint8_t {
  Document,               ///< Document root node.
  Element,                ///< Element node, e.g. `<rect/>`.
  Data,                   ///< Character data (text) node.
  CData,                  ///< `<![CDATA[...]]>` section node.
  Comment,                ///< `<!-- ... -->` comment node.
  DocType,                ///< `<!DOCTYPE ...>` declaration node.
  ProcessingInstruction,  ///< `<?target ...?>` processing instruction node.
  XMLDeclaration,         ///< `<?xml ...?>` declaration node.
};

/// Ostream output operator for \ref XMLNodeType (and \ref XMLNode::Type).
inline std::ostream& operator<<(std::ostream& os, const XMLNodeType& type) {
  switch (type) {
    case XMLNodeType::Document: return os << "Document";
    case XMLNodeType::Element: return os << "Element";
    case XMLNodeType::Data: return os << "Data";
    case XMLNodeType::CData: return os << "CData";
    case XMLNodeType::Comment: return os << "Comment";
    case XMLNodeType::DocType: return os << "DocType";
    case XMLNodeType::ProcessingInstruction: return os << "ProcessingInstruction";
    case XMLNodeType::XMLDeclaration: return os << "XMLDeclaration";
  }
  return os << "Unknown";
}

}  // namespace donner::xml
