#pragma once
/// @file

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <type_traits>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

#include "donner/base/EcsRegistry.h"
#include "donner/base/Path.h"
#include "donner/base/Transform.h"
#include "donner/svg/core/ClipRule.h"
#include "donner/svg/resources/FontCatalogTypes.h"

namespace donner::svg::components {

struct SharedClipPathsComponent;

/**
 * Stores a computed clip path, which is used to clip the rendering of an entity.
 *
 * CSS basic-shape clips are stored directly on the element, while `<clipPath>` references share an
 * immutable DAG of \ref ClipPathList nodes so retained clip records scale with the number of
 * elements plus `<clipPath>` children instead of multiplying across referencing elements or nested
 * visits.
 */
struct ComputedClipPathsComponent {
  /// Information about a specific shape or group marker within a clip path.
  struct ClipPath {
    /// The path of the clip path, never null. Records built from the same clip child share one
    /// path, so a clip path referenced by many elements is stored once.
    std::shared_ptr<const Path> path;

    /// Transform to the clip path from the enclosing reference space.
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

    /// Nonzero for a group marker: number of immediately preceding flattened records forming its
    /// geometry.
    std::size_t groupPathCount = 0;
  };

  struct ClipPathList;

  /// Reference to a nested `<clipPath>`'s shared record list, transformed and layer-shifted on
  /// traversal instead of copying its records into every referencing list.
  struct NestedClipPath {
    /// Referenced `<clipPath>`'s shared record list, never null.
    std::shared_ptr<const ClipPathList> list;

    /// Transform from the nested `<clipPath>`'s reference space into the enclosing `<clipPath>`'s
    /// reference space (or identity when \ref resetsToRootSpace is true).
    Transform2d parentFromNested;

    /// Offset added to every record's relative layer within \ref list.
    int layerOffset = 0;

    /// True when an `objectBoundingBox` clip is attached directly to a `<clipPath>` element, whose
    /// unmodeled container box maps straight to the root clip space.
    bool resetsToRootSpace = false;
  };

  /// Entry in a shared `<clipPath>` record list: either a direct shape/group-marker or a nested
  /// `<clipPath>` reference.
  using ClipEntry = std::variant<ClipPath, NestedClipPath>;

  /// Immutable clip record list shared across all referencing elements and nested `<clipPath>`
  /// visits.
  struct ClipPathList {
    /// Ordered entries in this `<clipPath>`'s own reference coordinate space.
    std::vector<ClipEntry> entries;
    /// Total number of flattened \ref ClipPath shapes produced when expanding \ref entries.
    std::size_t flattenedCount = 0;
  };

  /// Direct CSS basic-shape clip on the element itself, when set.
  std::optional<ClipPath> basicShape;
  /// Shared `<clipPath>` record DAG when `clip-path: url(#...)` resolves to a valid `<clipPath>`.
  std::shared_ptr<const ClipPathList> sharedList;

  /// Faces whose accepted glyph/shape paths formed this consumer's clip, including nested clips.
  std::vector<FontFaceDependency> fontDependencies;
  uint64_t fontResourceRevision = 0;
  /// \ref FontManager::hostFontKey when this was prepared; a different key makes it stale.
  uint64_t hostFontKey = 0;

  /// Returns true when this component expands to zero clip shapes.
  [[nodiscard]] bool empty() const { return flattenedCount() == 0; }

  /// Total number of flattened \ref ClipPath shapes represented by this component.
  [[nodiscard]] std::size_t flattenedCount() const {
    if (basicShape.has_value()) {
      return 1u;
    }
    return sharedList ? sharedList->flattenedCount : 0u;
  }

  /**
   * Visits every resolved \ref ClipPath in draw order, composing nested transforms and layer
   * offsets on the fly. If \p callback returns `bool`, returning `false` stops traversal early.
   *
   * @param callback Visitor invoked with `const ClipPath&`.
   * @return False if \p callback returned `false` to stop traversal; true otherwise.
   */
  template <typename Callback>
  bool forEachClipPath(Callback&& callback) const {
    if (basicShape.has_value()) {
      return invokeClipCallback(callback, *basicShape);
    }
    if (!sharedList) {
      return true;
    }
    return traverseClipList(*sharedList, Transform2d(), /*baseLayer=*/0, callback);
  }

  /// If this component expands to a single layer-0 shape without group markers, returns it.
  [[nodiscard]] std::optional<ClipPath> singleLayerZeroClipPath() const {
    if (flattenedCount() != 1u) {
      return std::nullopt;
    }
    std::optional<ClipPath> single;
    forEachClipPath([&](const ClipPath& shape) {
      if (shape.layer == 0 && shape.groupPathCount == 0) {
        single = shape;
      }
    });
    return single;
  }

  /// Materializes the flattened sequence of \ref ClipPath shapes for inspection and testing.
  [[nodiscard]] std::vector<ClipPath> flattenedClipPaths() const {
    std::vector<ClipPath> flattened;
    flattened.reserve(flattenedCount());
    forEachClipPath([&](const ClipPath& shape) { flattened.push_back(shape); });
    return flattened;
  }

  /// Total clip records and references retained across \p registry, counting shared record lists
  /// once.
  [[nodiscard]] static std::size_t retainedRecordCount(const Registry& registry);

private:
  template <typename Callback>
  static bool invokeClipCallback(Callback& callback, const ClipPath& shape) {
    if constexpr (std::is_same_v<std::invoke_result_t<Callback&, const ClipPath&>, bool>) {
      return callback(shape);
    } else {
      callback(shape);
      return true;
    }
  }

  template <typename Callback>
  static bool traverseClipList(const ClipPathList& list, const Transform2d& rootClipFromReference,
                               int baseLayer, Callback& callback) {
    for (const ClipEntry& entry : list.entries) {
      if (const auto* shape = std::get_if<ClipPath>(&entry)) {
        ClipPath resolved = *shape;
        if (resolved.groupPathCount == 0) {
          resolved.parentFromEntity = shape->parentFromEntity * rootClipFromReference;
        }
        resolved.layer = baseLayer + shape->layer;
        if (!invokeClipCallback(callback, resolved)) {
          return false;
        }
      } else {
        const auto& nested = std::get<NestedClipPath>(entry);
        const Transform2d rootClipFromNested =
            nested.resetsToRootSpace ? Transform2d()
                                     : (nested.parentFromNested * rootClipFromReference);
        if (!traverseClipList(*nested.list, rootClipFromNested, baseLayer + nested.layerOffset,
                              callback)) {
          return false;
        }
      }
    }
    return true;
  }

  static std::size_t countRetainedListRecords(const ClipPathList* list,
                                              std::unordered_set<const ClipPathList*>& visited) {
    if (list == nullptr || !visited.insert(list).second) {
      return 0;
    }
    std::size_t total = list->entries.size();
    for (const ClipEntry& entry : list->entries) {
      if (const auto* nested = std::get_if<NestedClipPath>(&entry)) {
        total += countRetainedListRecords(nested->list.get(), visited);
      }
    }
    return total;
  }
};

/**
 * Clip geometry of one `<clipPath>` child, attached to the entity that owns the source geometry
 * and shared by every \ref ComputedClipPathsComponent::ClipPath built from it. A shape has one
 * path; text has one path per glyph outline. Removed together with the computed clip paths.
 */
struct SharedClipGeometryComponent {
  /// Shared paths in source order, built when the first clip record is created from this entity.
  std::vector<std::shared_ptr<const Path>> paths;
  /// Faces consulted while building \ref paths. Every element whose clip reuses the paths depends
  /// on them too.
  std::vector<FontFaceDependency> fontDependencies;
  /// True once \ref paths has been built, even when it is empty.
  bool built = false;
};

/**
 * Shared clip record list cached on a `<clipPath>` entity for the lifetime of the current render
 * tree. Removed together with \ref ComputedClipPathsComponent and \ref SharedClipGeometryComponent.
 */
struct SharedClipPathsComponent {
  /// Upper bound on linear row/column L1 norms and translation entries for composed transforms
  /// inside \ref list.
  struct TransformBounds {
    double maxLinearNorm = 1.0;
    double maxTranslation = 0.0;
  };

  /// Immutable record list for this `<clipPath>` in its own reference coordinate space, or null
  /// when the `<clipPath>` has no valid clip geometry.
  std::shared_ptr<const ComputedClipPathsComponent::ClipPathList> list;
  /// Faces consulted while building \ref list and its nested `<clipPath>` dependencies.
  std::vector<FontFaceDependency> fontDependencies;
  /// Maximum relative `<clipPath>` nesting depth entered while building \ref list (0 for a leaf).
  int maxRelativeDepth = 0;
  /// Total `<clipPath>` reference visits consumed while building \ref list.
  std::size_t visitCount = 0;
  /// Magnitude bounds of relative transforms inside \ref list.
  TransformBounds transformBounds;
  /// True once this `<clipPath>`'s cycle-free record list has been built.
  bool built = false;

  /// Top-level (`depth == 0`) cache when this `<clipPath>` reaches a cycle, allowing multiple
  /// elements referencing the same cyclic `<clipPath>` to share one record list without altering
  /// nested cycle breaking at `depth > 0`.
  std::shared_ptr<const ComputedClipPathsComponent::ClipPathList> topLevelCyclicList;
  /// Faces consulted while building \ref topLevelCyclicList.
  std::vector<FontFaceDependency> topLevelCyclicFontDependencies;
  /// True once \ref topLevelCyclicList has been built at `depth == 0`.
  bool topLevelCyclicBuilt = false;
};

inline std::size_t ComputedClipPathsComponent::retainedRecordCount(const Registry& registry) {
  std::unordered_set<const ClipPathList*> visited;
  std::size_t records = 0;
  for (const auto& [entity, clip] : registry.view<const ComputedClipPathsComponent>().each()) {
    if (clip.basicShape.has_value()) {
      ++records;
    }
    if (clip.sharedList) {
      ++records;
      records += countRetainedListRecords(clip.sharedList.get(), visited);
    }
  }
  for (const auto& [entity, shared] : registry.view<const SharedClipPathsComponent>().each()) {
    records += countRetainedListRecords(shared.list.get(), visited);
    records += countRetainedListRecords(shared.topLevelCyclicList.get(), visited);
  }
  return records;
}

}  // namespace donner::svg::components
