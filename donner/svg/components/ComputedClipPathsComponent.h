#pragma once
/// @file

#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

#include "donner/base/EcsRegistry.h"
#include "donner/base/Path.h"
#include "donner/base/Transform.h"
#include "donner/svg/core/ClipRule.h"
#include "donner/svg/resources/FontCatalogTypes.h"

namespace donner::svg::components {

/**
 * Stores a computed clip path, which is used to clip the rendering of an entity.
 *
 * Aggregates together all paths that compose a clip path, including nested clip paths.
 */
struct ComputedClipPathsComponent {
  /// Information about a specific shape within a clip path.
  struct ClipPath {
    /// The path of the clip path, never null. Records copied from the same clip child share one
    /// path, so a clip path referenced by many elements is stored once.
    std::shared_ptr<const Path> path;

    /// Transform to the clip path from the parent entity.
    Transform2d parentFromEntity;

    /// Computed clip rule for this path.
    ClipRule clipRule = ClipRule::NonZero;

    /// Basic shapes specify their own rule, independently of the element clip-rule property.
    bool hasOwnClipRule = false;

    /**
     * Nested clip paths immediately precede their referencing shape at a greater layer index.
     * Their union intersects only that shape. The resulting sibling shapes at the same layer
     * are unioned together.
     */
    int layer = 0;

    /// Nonzero for a group marker: number of immediately preceding records forming its geometry.
    std::size_t groupPathCount = 0;
  };

  /// Total clip records retained across \p registry, counting shared record lists once.
  static std::size_t retainedRecordCount(const Registry& registry) {
    std::size_t records = 0;
    for (const auto& [entity, clip] : registry.view<const ComputedClipPathsComponent>().each()) {
      records += clip.clipPaths.size();
    }
    return records;
  }

  /// All clip paths, in order they need to be applied based on their layer.
  std::vector<ClipPath> clipPaths;
  /// Faces whose accepted glyph/shape paths formed this consumer's clip, including nested clips.
  std::vector<FontFaceDependency> fontDependencies;
  uint64_t fontResourceRevision = 0;
  /// \ref FontManager::hostFontKey when this was prepared; a different key makes it stale.
  uint64_t hostFontKey = 0;
};

/**
 * Clip geometry of one `<clipPath>` child, attached to the entity that owns the source geometry
 * and shared by every \ref ComputedClipPathsComponent::ClipPath copied from it. A shape has one
 * path; text has one path per glyph outline. Removed together with the computed clip paths.
 */
struct SharedClipGeometryComponent {
  /// Shared paths in source order, built when the first clip record is copied from this entity.
  std::vector<std::shared_ptr<const Path>> paths;
  /// Faces consulted while building \ref paths. Every element whose clip reuses the paths depends
  /// on them too.
  std::vector<FontFaceDependency> fontDependencies;
  /// True once \ref paths has been built, even when it is empty.
  bool built = false;
};

}  // namespace donner::svg::components
