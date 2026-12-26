#pragma once
/// @file

#include <cstdint>
#include <ostream>
#include <string>
#include <string_view>

#include "donner/base/EcsRegistry.h"
#include "donner/base/Expected.h"
#include "donner/base/RcString.h"

namespace donner::xml {

class XMLDocument;
class XMLNode;

/// Reason why XML serialization refused a node or document.
enum class WriteErrorType : std::uint8_t {
  InvalidName,                   ///< An element, attribute, or PI name is not a valid XML name.
  InvalidCharacter,              ///< A string contains bytes forbidden in XML 1.0.
  InvalidComment,                ///< A comment contains `--` or ends with `-`.
  InvalidCData,                  ///< A CDATA section contains `]]>`.
  InvalidProcessingInstruction,  ///< A processing instruction contains `?>` or reserved target.
  NestingLimitExceeded,          ///< The tree exceeds the writer's maximum nesting depth.
};

/// Returns the human-readable name for \p type.
inline std::string_view WriteErrorName(WriteErrorType type) {
  switch (type) {
    case WriteErrorType::InvalidName: return "InvalidName";
    case WriteErrorType::InvalidCharacter: return "InvalidCharacter";
    case WriteErrorType::InvalidComment: return "InvalidComment";
    case WriteErrorType::InvalidCData: return "InvalidCData";
    case WriteErrorType::InvalidProcessingInstruction: return "InvalidProcessingInstruction";
    case WriteErrorType::NestingLimitExceeded: return "NestingLimitExceeded";
  }
  return "Unknown";
}

/// Error returned when a tree cannot be written as well-formed XML without dropping content.
struct WriteError {
  WriteErrorType type;  ///< Kind of error.
  RcString message;     ///< Description for developers.

  /// Equality operator.
  friend bool operator==(const WriteError& lhs, const WriteError& rhs) = default;

  /// Stream output operator.
  friend std::ostream& operator<<(std::ostream& os, const WriteError& error) {
    return os << WriteErrorName(error.type) << ": " << error.message;
  }
};

/// Optional customization for writing raw ECS tree entities.
struct XmlEntityWriteOptions {
  /// Returns true for entities that should be omitted (for example shadow trees).
  bool (*skipEntity)(const Registry&, Entity) = nullptr;
  /// Returns true for element entities created without an `XMLNodeTypeComponent`.
  bool (*isElementEntity)(const Registry&, Entity) = nullptr;
  /// Emit `xmlns="http://www.w3.org/2000/svg"` on the root element when unprefixed and missing.
  bool addSvgXmlnsIfMissing = false;
};

/**
 * Validate whether \p name is a valid XML 1.0 NCName (no colon, valid start/name chars).
 *
 * @param name Candidate local name or namespace prefix.
 */
bool IsValidXmlNCName(std::string_view name);

/**
 * Write \p root and its descendants as well-formed XML without adding whitespace.
 * Refuses unrepresentable names, characters, comments, CDATA, or PIs rather than omitting them.
 *
 * @param root Entity handle carrying a `TreeComponent`.
 * @param options Optional skip predicate and root namespace behavior.
 * @return Serialized XML bytes, or a \ref WriteError.
 */
Expected<std::string, WriteError> WriteXmlEntity(EntityHandle root,
                                                 XmlEntityWriteOptions options = {});

/**
 * Write \p node and its descendants as well-formed XML without adding whitespace.
 *
 * @param node Node to serialize.
 * @return Serialized XML bytes, or a \ref WriteError.
 */
Expected<std::string, WriteError> WriteXmlNode(const XMLNode& node);

/**
 * Write all children of \p document as well-formed XML without adding whitespace.
 *
 * @param document Document to serialize.
 * @return Serialized XML bytes, or a \ref WriteError.
 */
Expected<std::string, WriteError> WriteXmlDocument(const XMLDocument& document);

}  // namespace donner::xml
