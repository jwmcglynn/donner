#pragma once
/// @file

#include <string>
#include <string_view>

#include "donner/base/EcsRegistry.h"
#include "donner/base/Expected.h"
#include "donner/base/xml/XMLWriter.h"

namespace donner::xml::internal {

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

}  // namespace donner::xml::internal
