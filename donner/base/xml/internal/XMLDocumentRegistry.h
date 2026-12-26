#pragma once
/// @file

#include <memory>

#include "donner/base/EcsRegistry_fwd.h"
#include "donner/base/xml/XMLDocument.h"

namespace donner::xml::internal {

/**
 * Rehydrate an \ref XMLDocument facade from an internal shared registry, initializing
 * XML document and namespace contexts if not yet present.
 *
 * @param registry Shared document registry to wrap.
 */
XMLDocument EnsureXMLDocumentFromRegistry(std::shared_ptr<Registry> registry);

}  // namespace donner::xml::internal
