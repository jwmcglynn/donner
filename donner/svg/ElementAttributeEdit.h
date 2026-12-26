#pragma once
/// @file

#include <optional>
#include <string_view>

#include "donner/base/ParseDiagnostic.h"
#include "donner/base/xml/XMLQualifiedName.h"

namespace donner::svg {

class SVGElement;

/**
 * Re-apply a type-specific attribute on \p element after its stored value was set or removed,
 * restoring default state on removal and invalidating dependent geometry, filter, and style state.
 *
 * Kept in its own translation unit separate from \ref ApplyLoadedElementAttribute so load-only
 * binaries do not link default-restoration or live-edit invalidation code.
 *
 * @param element Edited element whose attribute storage has already been updated.
 * @param name Qualified name of the attribute that was set or removed.
 * @return Parse error or warning diagnostic for the edited value, if any.
 */
std::optional<ParseDiagnostic> ApplyEditedTypedAttribute(const SVGElement& element,
                                                         const xml::XMLQualifiedNameRef& name);

}  // namespace donner::svg
