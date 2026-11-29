#pragma once
/// @file

#include <array>
#include <cstddef>
#include <memory>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include "donner/base/EcsRegistry.h"
#include "donner/base/VectorMap.h"
#include "donner/svg/SVGDocumentHandle.h"
#include "donner/svg/resources/FontCatalogTypes.h"

namespace donner::svg::components {

struct FontPaintDependenciesComponent;

/// Advance the document's font-preparation epoch so cached dependency evidence is rebuilt.
/// @param registry Document registry whose preparation state changed.
void InvalidateFontResourcePreparation(Registry& registry);

/// A render scope accepts exclusions only after its caller completes the corresponding traversal.
class ScopedFontResourceRender {
public:
  /// Start a render scope and optionally identify the root covered by its traversal.
  /// @param registry Document registry containing the render scope state.
  /// @param coverageRoot Root of the covered tree, or null until set later.
  explicit ScopedFontResourceRender(Registry& registry, Entity coverageRoot = entt::null);
  ~ScopedFontResourceRender();
  ScopedFontResourceRender(const ScopedFontResourceRender&) = delete;
  ScopedFontResourceRender& operator=(const ScopedFontResourceRender&) = delete;
  /// Publish render coverage; an incomplete scope is not usable as font evidence.
  /// @param completed Whether the corresponding traversal reached completion.
  void finish(bool completed = true);
  /// Set the covered root of an active outermost render scope.
  /// @param root Root whose rendered descendants were traversed.
  void setCoverageRoot(Entity root);
  /// Record whether an entity was painted or excluded during an active render scope.
  /// @param registry Document registry containing the render scope state.
  /// @param entity Rendered or excluded entity.
  /// @param excluded True when the entity was excluded rather than painted.
  static void recordDraw(Registry& registry, Entity entity, bool excluded);

private:
  Registry& registry_;
  bool finished_ = false;
  bool outermost_ = false;
};

/**
 * A frame-local snapshot of the font dependencies and resolved reference ranges of the render
 * tree. Component pointers never survive construction. Build before resource refresh removes
 * geometry, then use the same snapshot to invalidate its actual consumers.
 */
class FontResourceGraph {
public:
  /// Choose between full prepared dependencies and completed rendered-frame evidence.
  enum class Purpose {
    CompleteTarget,  ///< Follow the complete prepared target subtree.
    RenderedFrame,   ///< Use only evidence from a completed render scope.
  };

  /// Owned result of following the prepared references reachable from a target.
  struct Collection {
    std::vector<FontFaceDependency> dependencies;
    std::vector<Entity> textRoots;  ///< Reached geometry owners, for guarded layout preparation.
    bool needsRender = false;
    bool resourceLimit = false;
  };

  /// Snapshot a prepared tree under the document access guard. Does not load any font.
  explicit FontResourceGraph(const Registry& registry);

  /// Collect main-tree instances beneath target, including `<use>` shadow children, and follow
  /// only their resolved paint/mask/marker ranges. A text span includes its containing text root.
  Collection collect(const Registry& registry, Entity target,
                     Purpose purpose = Purpose::CompleteTarget) const;

  /// Mark consumers of changed geometry through the references captured before refresh.
  /// Ordinary ancestor-layer propagation remains the renderer's existing dirty-entity path.
  void invalidateDependents(Registry& registry, std::span<const Entity> changedOwners) const;
  /// Refresh per-instance font evidence after resources change without rebuilding graph edges.
  /// @param registry Document registry with current font and instance metadata.
  void refreshMetadata(const Registry& registry);

private:
  struct Instance {
    Entity storageEntity = entt::null;
    Entity geometryOwner = entt::null;
    int drawOrder = 0;
    bool visible = false;
    bool textRoot = false;
    bool needsRender = false;
    bool resourceLimit = false;
    bool renderedNeedsRender = false;
    bool renderedResourceLimit = false;
    bool excludedFromRender = false;
    std::vector<FontFaceDependency> geometryDependencies;
    std::vector<FontFaceDependency> dependencies;
    std::vector<FontFaceDependency> renderedDependencies;
  };

  static Instance snapshotInstance(const Registry& registry, Entity entity,
                                   std::span<const FontFaceDependency> current,
                                   const Instance* previous = nullptr);
  static void appendGeometryDependencies(Instance& instance, const Registry& registry,
                                         Entity dataEntity,
                                         std::span<const FontFaceDependency> current);
  static void appendPaintDependencies(Instance& instance,
                                      const FontPaintDependenciesComponent& paint,
                                      std::span<const FontFaceDependency> current);
  bool initializeIntervals();
  void addInstanceReferences(const Registry& registry, std::size_t index);
  std::optional<std::size_t> containingTextRootIndex(const Registry& registry, Entity target,
                                                     Collection& result) const;
  std::vector<std::size_t> collectSeeds(const Registry& registry, Entity target,
                                        Collection& result) const;
  struct DependencyAccumulator;
  void appendCollectedInstance(Collection& result, std::size_t index, Purpose purpose,
                               DependencyAccumulator& dependencies) const;
  std::optional<std::size_t> findInstanceIndex(Entity entity) const;
  void addEdge(std::size_t consumer, std::size_t dependency);
  void addRange(std::size_t consumer, Entity first, Entity last);

  std::vector<Instance> instances_;
  std::vector<std::size_t> indices_;
  // Leaves [N, 2N) are instances; inner nodes represent intervals in draw order. Reference
  // edges cover a range with O(log N) nodes instead of copying its descendants per consumer.
  std::vector<std::vector<std::size_t>> dependencies_;
  std::vector<std::vector<std::size_t>> consumers_;
  bool resourceLimit_ = false;
};

/// Bounded reuse within one render preparation or font-refresh traversal. No entry survives the
/// operation, and preparation changes invalidate both the graph and its target collections.
class FontResourceGraphCache {
public:
  /// New compute ceiling: 1024 passes over the existing 32 Ki parsed-child entity envelope.
  static constexpr std::size_t kMaximumWork = 32 * 1024 * 1024;
  /// Work and reuse counters for one cache lifetime.
  struct Stats {
    std::size_t graphBuilds = 0;        ///< Dependency graphs constructed.
    std::size_t targetCollections = 0;  ///< Target traversals computed.
    std::size_t cacheHits = 0;          ///< Target collections reused.
    /// Charged units. The ceiling applies to this counter's current value, so a caller-owned
    /// counter that starts above zero leaves that much less room.
    std::size_t work = 0;
    bool resourceLimit = false;  ///< True after the work ceiling is exhausted.
    /// Collections answered without building a graph because the document renders nothing that
    /// depends on a font.
    std::size_t fontIndependentCollections = 0;
    /// Units of document the font-independence scan visited, charged or not: one per filter,
    /// filter graph node, paint capture, rendering instance and filter function list entry.
    std::size_t fontIndependenceScanUnits = 0;
  };
  /// Create a cache using caller-owned counters or internal counters.
  /// @param stats Optional counters that must outlive the cache.
  explicit FontResourceGraphCache(Stats* stats = nullptr) : stats_(stats ? stats : &ownedStats_) {}
  /// Snapshot dependency evidence before a font-resource refresh changes geometry.
  /// @param document Document whose prepared graph should be retained for invalidation.
  void preserveBeforeRefresh(const SVGDocumentHandle& document);
  /// Invalidate consumers of changed geometry and refresh retained font metadata.
  /// @param document Document whose font resources were refreshed.
  /// @param changedOwners Geometry owners whose dependents may need repainting.
  void finishRefresh(const SVGDocumentHandle& document, std::span<const Entity> changedOwners);
  /// Collect a target's font dependencies, reusing valid evidence within this cache lifetime.
  /// @param document Document containing the target.
  /// @param target Entity whose dependency closure is requested.
  /// @param purpose Whether to use full prepared or completed rendered-frame evidence.
  /// @return Dependencies and render/limit state for the target.
  FontResourceGraph::Collection collect(
      const SVGDocumentHandle& document, Entity target,
      FontResourceGraph::Purpose purpose = FontResourceGraph::Purpose::CompleteTarget);

private:
  struct Entry {
    std::weak_ptr<DocumentState> document;
    uint64_t documentRevision = 0;
    uint64_t preparationEpoch = 0;
    bool completedScope = false;
    std::vector<FontFaceDependency> faces;
    std::unique_ptr<FontResourceGraph> graph;
    /// Cached target result bound to the render scope that last reused it.
    struct TargetCollection {
      FontResourceGraph::Collection value;  ///< Owned dependency result.
      uint64_t renderScopeToken = 0;  ///< Render-scope token last associated with this result.
    };
    std::array<VectorMap<Entity, TargetCollection>, 2> targets;
    std::size_t collectionWork = 0;
    std::size_t buildWork = 0;
    bool matches(const SVGDocumentHandle& currentDocument, uint64_t epoch,
                 const std::vector<FontFaceDependency>& currentFaces, bool scopeComplete) const;
  };
  bool reserve(std::size_t work);
  /**
   * The collection of a document whose rendering cannot depend on a font resource, answered
   * without building the dependency graph; empty when the document may depend on one. Such a
   * document holds no text, no length resolved against font metrics, no nested SVG document (whose
   * text would be a dependency of its own), no filter image (which can render a fragment or
   * document that has text), no filter function list naming an element (a fragment the collection
   * reports as unprepared), no paint capture that recorded a face, a child document or a resource
   * limit, and no overflowed font dependency list (a resource limit the collection reports). Its
   * collection has no dependencies and nothing unprepared for every target, whatever its revision.
   * A spent ceiling is reported before the document is read, and the scan admits each item
   * against the remaining ceiling before reading it.
   */
  std::optional<FontResourceGraph::Collection> collectFontIndependent(
      const Registry& registry, Entity target, FontResourceGraph::Purpose purpose);
  Entry& findOrCreateEntry(const DocumentState* document);
  bool prepareEntry(Entry& entry, const SVGDocumentHandle& document);
  Stats ownedStats_;
  Stats* stats_;
  VectorMap<const DocumentState*, std::unique_ptr<Entry>> entries_;
};

}  // namespace donner::svg::components
