#pragma once
/// @file

#include "donner/base/EcsRegistry_fwd.h"

namespace donner::svg::components {

/**
 * A component attached to entities in the shadow tree, indicating which light entity they are
 * mirroring. This component exists on every shadow entity, forming a one-to-one mapping between
 * shadow entities and light entities.
 */
struct ShadowEntityComponent {
  /// The entity that this shadow entity is mirroring.
  Entity lightEntity;
};

/**
 * Indicates root of an instantiated shadow tree, where the light entity is is the target of the
 * href, e.g. a \ref xml_symbol element.
 */
struct ShadowTreeRootComponent {
  /// The entity of the source (e.g. \ref xml_use) element that instantiated this shadow tree.
  Entity sourceEntity;
};

/**
 * On the root of an offscreen branch, which has no tree parent: the element at whose place in the
 * document the branch stands. Percentages in the branch refer to the viewport around that element,
 * unless an instance or an \ref xml_svg inside the branch creates a nearer one.
 */
struct OffscreenBranchPlaceComponent {
  /// The filtered element for \ref xml_feImage, which renders its target like an \ref xml_use.
  /// Otherwise the \ref xml_pattern, \ref xml_mask or \ref xml_marker that the branch copies.
  Entity element;
};

}  // namespace donner::svg::components
