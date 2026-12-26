#pragma once
/// @file

#include "donner/base/EcsRegistry.h"
#include "donner/base/RcStringOrRef.h"

namespace donner::svg::components {

/**
 * Central mutation service for SVG DOM tree edits.
 *
 * \ref TreeMutation is the public SVG layer's single path for inserting,
 * replacing, and detaching SVG element entities. It wraps the low-level
 * \ref donner::components::TreeComponent link operations with SVG-specific
 * validation, dirty-flag propagation, render-tree invalidation, and
 * node-lifetime state updates.
 */
class TreeMutation {
public:
  /**
   * Set an XML node value under document write access and refresh affected selector caches. Setting
   * the value that the node already has changes nothing and does not raise the document revision.
   * @param node XML node to modify.
   * @param value New node value.
   */
  static void SetValue(EntityHandle node, const RcStringOrRef& value);

  /**
   * Invalidate nonlocal selector results after an element's emptiness changes. Does nothing when
   * no stylesheet has a selector that depends on text content.
   * @param element Modified element; the caller holds document write access.
   */
  static void InvalidateTextContentStyles(EntityHandle element);

  /**
   * Insert \p newNode as a child of \p parent before \p referenceNode.
   *
   * If \p referenceNode is invalid, \p newNode is appended.
   *
   * @param parent Parent entity to receive the child.
   * @param newNode Entity to insert.
   * @param referenceNode Existing child to insert before, or an invalid handle to append.
   */
  static void InsertBefore(EntityHandle parent, EntityHandle newNode,
                           EntityHandle referenceNode = EntityHandle());

  /**
   * Append \p child as the last child of \p parent.
   *
   * @param parent Parent entity to receive the child.
   * @param child Entity to append.
   */
  static void AppendChild(EntityHandle parent, EntityHandle child);

  /**
   * Replace \p oldChild with \p newChild under \p parent.
   *
   * @param parent Parent entity whose child is replaced.
   * @param newChild Replacement entity.
   * @param oldChild Existing child to detach.
   */
  static void ReplaceChild(EntityHandle parent, EntityHandle newChild, EntityHandle oldChild);

  /**
   * Remove \p child from \p parent.
   *
   * The child entity and its descendants remain alive as a detached subtree.
   *
   * @param parent Parent entity whose child is removed.
   * @param child Existing child to detach.
   */
  static void RemoveChild(EntityHandle parent, EntityHandle child);

  /**
   * Remove \p entity from its parent, if it has one.
   *
   * @param entity Entity to detach from its parent.
   */
  static void Remove(EntityHandle entity);

  /**
   * Put \p node back where \ref Remove took it from. Unlike after \ref InsertBefore, \p node splits
   * the text of \p parent at the same place as before. The children and the text of \p parent must
   * not have changed since the removal.
   *
   * @param parent Former parent of \p node.
   * @param node Removed entity.
   * @param nextSibling Former next sibling of \p node, or an invalid handle if it was the last
   *   child.
   */
  static void UndoRemove(EntityHandle parent, EntityHandle node, EntityHandle nextSibling);
};

}  // namespace donner::svg::components
