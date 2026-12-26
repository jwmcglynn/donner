#pragma once
/// @file

#include "donner/base/EcsRegistry.h"
#include "donner/svg/DocumentState.h"

namespace donner::svg::components {

/**
 * Collects detached SVG DOM subtrees when no public handles retain them.
 */
class NodeLifetimeCollector {
public:
  /**
   * Queue a detached subtree root for future collection.
   *
   * @param registry Document registry.
   * @param detachedRoot Root entity of the detached subtree.
   */
  static void EnqueueDetachedRoot(Registry& registry, Entity detachedRoot);

  /**
   * Whether \p node keeps the detached subtree that contains it from being collected, because a
   * public handle refers to it or because it is the root element of the document.
   *
   * @param node Node of the document.
   */
  static bool IsRetained(EntityHandle node);

  /**
   * Return current detached-node diagnostics for a document registry.
   *
   * @param registry Document registry.
   */
  static DetachedNodeDiagnostics Diagnostics(Registry& registry);

  /**
   * Collect every queued detached subtree that has no public wrapper references. If a subtree that
   * was never inserted could not be freed when its last handle went away, look for it too. While
   * collection is deferred, nothing is freed, and the next release or collection does it.
   *
   * @param registry Document registry.
   */
  static void Collect(Registry& registry);

  /**
   * Free the detached subtree that contains \p node if no public handle refers to a node in it.
   * Call this after the last public handle to \p node went away.
   *
   * @param node Detached node of the document.
   */
  static void CollectReleased(EntityHandle node);

  /// A node in a detached tree that another node is about to leave.
  struct DetachedNeighbor {
    Entity node = entt::null;  ///< Node that stays, or null if no detached tree is left.
    Entity root = entt::null;  ///< Root of the tree.
  };

  /**
   * Find a neighbor of \p node if a move or removal of \p node leaves a detached tree. Call this
   * before the change, and \ref CollectLeft after it.
   *
   * @param node Node that is about to leave its parent.
   */
  static DetachedNeighbor NeighborInDetachedTree(EntityHandle node);

  /**
   * Free the detached tree of \p neighbor if no public handle refers to a node in it. A node that
   * leaves a tree can be the last one that kept it, and no handle goes away then.
   *
   * @param registry Document registry.
   * @param neighbor Result of \ref NeighborInDetachedTree.
   */
  static void CollectLeft(Registry& registry, const DetachedNeighbor& neighbor);
};

}  // namespace donner::svg::components
