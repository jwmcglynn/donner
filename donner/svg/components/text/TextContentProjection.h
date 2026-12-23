#pragma once
/// @file

#include <cstddef>

#include "donner/base/EcsRegistry.h"
#include "donner/base/xml/XMLNode.h"
#include "donner/base/xml/components/TreeComponent.h"
#include "donner/svg/components/text/TextComponent.h"

namespace donner::svg::components {

/**
 * Replace the direct text of \p text with the text and CDATA children of \p node, split into chunks
 * at its child elements.
 *
 * @param text Component to update.
 * @param node XML element whose children are read.
 * @param contentBytes Total size of the text and CDATA children, reserved up front.
 */
void ProjectDirectText(TextComponent& text, const xml::XMLNode& node, std::size_t contentBytes);

/**
 * Returns true if \p child separates the direct text around it into two chunks. Elements do,
 * including those created without an XML node; text, CDATA and comment nodes do not.
 *
 * @param child Child of a text content element.
 */
bool SplitsDirectText(EntityHandle child);

/**
 * Calls \p func for each child of \p element that separates its direct text, in order.
 *
 * @param element Text content element.
 * @param func Function that takes the child's \ref EntityHandle.
 */
template <typename Func>
void ForAllChildrenSplittingText(EntityHandle element, const Func& func) {
  donner::components::ForAllChildren(element, [&func](EntityHandle child) {
    if (SplitsDirectText(child)) {
      func(child);
    }
  });
}

/**
 * Put all direct text of \p element before its child elements, so that text added next follows
 * them.
 *
 * @param element Element with a \ref TextComponent.
 */
void PlaceTextBeforeChildren(EntityHandle element);

/**
 * Set where \p child, which has just been inserted, splits the direct text of its parent. Takes
 * constant time for a child element inserted next to another one or at the end. Does nothing if the
 * parent has no text or \p child does not split it.
 *
 * Removing a child needs no counterpart: the text on both sides then lies between the same
 * children.
 *
 * @param child Inserted node.
 */
void SplitDirectTextAtInsertedChild(EntityHandle child);

/**
 * Let \p newChild split the text of its parent where \p oldChild did.
 *
 * @param newChild Node that has just replaced \p oldChild.
 * @param oldChild Replaced node.
 */
void SplitDirectTextAtReplacedChild(EntityHandle newChild, EntityHandle oldChild);

/**
 * Get the direct text of an element between two child elements.
 *
 * @param text Text of the element.
 * @param begin First chunk.
 * @param end Chunk after the last one.
 */
RcString JoinTextChunks(const TextComponent& text, std::size_t begin, std::size_t end);

/**
 * Get the index of the first chunk after \p child.
 *
 * @param text Text of the parent.
 * @param child Child element that splits the text.
 * @param previous Result for the child element before \p child, or 0 for the first one.
 */
std::size_t FirstChunkAfterChild(const TextComponent& text, EntityHandle child,
                                 std::size_t previous);

}  // namespace donner::svg::components
