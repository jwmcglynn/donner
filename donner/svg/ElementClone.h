#pragma once
/// @file

#include <span>
#include <utility>

#include "donner/base/EcsRegistry.h"
#include "donner/base/xml/XMLDocument.h"

namespace donner::svg::details {

/**
 * Copy the state of an element to a new element of the same type, for \ref SVGElement::cloneNode.
 *
 * This copies the attributes and what was parsed from them or set through a typed setter, each as
 * it is. State that Donner computes, such as layout, loaded images and animation progress, is not
 * copied.
 *
 * @param source Element to copy from. The caller holds document write access.
 * @param target New element in the same document, which has its final children.
 * @param copyText Whether to copy the element's own text, which the DOM treats as child nodes.
 */
void CopyElementState(EntityHandle source, EntityHandle target, bool copyText);

/**
 * Give copied elements the current text of their originals as XML nodes, for
 * \ref SVGElement::cloneNode. An insertion below an element that is in the source writes these
 * nodes. A copy gets none if the text that it stores itself, such as that of a \ref xml_text, is
 * already written in the same way.
 *
 * @param document XML document that the elements belong to.
 * @param clones Pairs of original and copy. Each copy has its final child elements.
 */
void CopyTextNodes(xml::XMLDocument document,
                   std::span<const std::pair<EntityHandle, EntityHandle>> clones);

}  // namespace donner::svg::details
