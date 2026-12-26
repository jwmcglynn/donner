#pragma once
/// @file

#include <string_view>

#include "donner/base/EcsRegistry.h"
#include "donner/base/RcString.h"

namespace donner::svg::components {

/**
 * Finds an attached document-tree entity with the given ID.
 *
 * Uses \ref SVGDocumentContext's ID map as the fast path. If that map points to a detached or
 * stale entity, falls back to a document-order tree scan so detached-but-held duplicate IDs do not
 * mask an attached element.
 *
 * @param registry Document registry.
 * @param id ID to resolve.
 * @return The attached entity with \p id, or `entt::null` when none exists.
 */
Entity FindAttachedEntityById(Registry& registry, const RcString& id);

/**
 * Finds the first attached element in document order with the given ID, by searching the document
 * if any element has the ID.
 *
 * @param registry Document registry.
 * @param id ID to resolve.
 * @return The attached entity with \p id, or `entt::null` when none exists.
 */
Entity FindFirstAttachedEntityById(Registry& registry, const RcString& id);

/**
 * Percent-decodes a URL fragment into the ID it names. This is the only place that decodes a
 * fragment.
 *
 * @param fragment Fragment without its leading `#`.
 * @return The decoded ID, or an empty string if it is not valid, NUL-free UTF-8.
 */
RcString DecodeFragmentId(std::string_view fragment);

/**
 * Finds the attached element that a URL fragment names, which is the one whose ID is the
 * percent-decoded fragment. SVG 2 does not say if an ID that equals the undecoded fragment also
 * matches. It does not here, as in Chrome.
 *
 * @see https://www.w3.org/TR/SVG2/linking.html#processingURL
 *
 * @param registry Document registry.
 * @param fragment Fragment without its leading `#`.
 * @return The attached entity, or `entt::null` when the fragment names none.
 */
Entity FindAttachedEntityByFragment(Registry& registry, const RcString& fragment);

}  // namespace donner::svg::components
