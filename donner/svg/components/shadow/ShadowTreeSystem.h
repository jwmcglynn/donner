#pragma once
/// @file

#include <functional>
#include <set>

#include "donner/base/EcsRegistry.h"
#include "donner/base/ParseDiagnostic.h"
#include "donner/base/ParseWarningSink.h"
#include "donner/base/RcString.h"
#include "donner/svg/components/shadow/ComputedShadowTreeComponent.h"
#include "donner/svg/components/shadow/ShadowBranch.h"
#include "donner/svg/graph/RecursionGuard.h"

// TODO(jwmcglynn): Automatically delete ComputedShadowTreeComponent when ShadowTreeComponent is
// removed.

namespace donner::svg::components {

/** Aggregate generated-entity and recursion budget shared by every shadow-tree source. */
class ShadowTreeResourceBudget {
public:
  /// Maximum shadow branches instantiated during one render-tree rebuild.
  static constexpr std::size_t kMaximumInstances = 4096;
  /// Maximum generated shadow entities retained during one render-tree rebuild.
  static constexpr std::size_t kMaximumGeneratedEntities = 16 * 1024;
  /// Maximum acyclic href-reference nesting within one branch.
  static constexpr std::size_t kMaximumReferenceDepth = 64;
  /// Maximum combined source-tree and href traversal depth within one branch.
  static constexpr std::size_t kMaximumTraversalDepth = 256;

  /// Reset counters before a full render-tree rebuild.
  void reset() { *this = {}; }

  /// Atomically reserve one fully preflighted branch before creating any entities.
  [[nodiscard]] bool reserve(std::size_t generatedEntities, std::size_t referenceDepth,
                             std::size_t traversalDepth);
  /// Latch rejection when preflight itself crosses a hard limit.
  void reject() { rejected_ = true; }

  /// Shadow branches admitted in the current render-tree rebuild.
  [[nodiscard]] std::size_t instances() const { return instances_; }
  /// Generated shadow entities admitted in the current rebuild.
  [[nodiscard]] std::size_t generatedEntities() const { return generatedEntities_; }
  /// Whether branch preflight exceeded a resource limit.
  [[nodiscard]] bool rejected() const { return rejected_; }

private:
  std::size_t instances_ = 0;
  std::size_t generatedEntities_ = 0;
  bool rejected_ = false;
};

/**
 * Type definition for a callback to process sized elements.
 * This allows systems that can't directly depend on LayoutSystem to request
 * sized element processing.
 *
 * @param registry ECS registry.
 * @param shadowEntity The shadow entity to create a computed component for.
 * @param useEntity The source \ref xml_use that may provide size override.
 * @param symbolEntity The target \ref xml_symbol entity whose properties might be overridden.
 * @param branchType The branch of \p useEntity that \p shadowEntity instantiates. This is \ref
 * ShadowBranchType::Main for a nested \ref xml_use, also inside an offscreen branch.
 * @param warningSink Output vector of parse errors, if any.
 * @return true if a component was created, false otherwise.
 */
using ShadowSizedElementHandler = std::function<bool(
    Registry& registry, Entity shadowEntity, EntityHandle useEntity, Entity symbolEntity,
    ShadowBranchType branchType, ParseWarningSink& warningSink)>;

/**
 * Instantiates shadow trees for elements that are not part of the main render graph, such as
 * \ref xml_use and \ref xml_pattern elements.
 *
 * @ingroup ecs_systems
 * @see https://www.w3.org/TR/SVG2/struct.html#UseShadowTree
 * @see https://www.w3.org/TR/SVG2/pservers.html#PaintServerTemplates
 */
class ShadowTreeSystem {
public:
  /// Reset aggregate shadow admission before a full render-tree rebuild.
  static void beginRebuild(Registry& registry);

  /**
   * Include the live in-document copies of affected sources and their shadow descendants. The
   * caller validates the selector dependency and old computed style of every returned entity before
   * it removes any computed styles.
   * @param registry Document registry, held for mutation.
   * @param entities Affected light entities. Shadow entities are appended on success.
   * @return False if an affected source reaches an unsupported or incomplete branch.
   */
  [[nodiscard]] static bool appendStyleOccurrences(Registry& registry,
                                                   std::vector<Entity>& entities);

  /**
   * Constructor.
   *
   * @param sizedElementHandler Optional callback for handling sized elements in shadow trees.
   */
  explicit ShadowTreeSystem(ShadowSizedElementHandler sizedElementHandler = nullptr)
      : sizedElementHandler_(std::move(sizedElementHandler)) {}

  /**
   * Destroy the instantiated shadow tree.
   *
   * @param registry The registry.
   * @param shadow The computed shadow tree component to tear down.
   */
  void teardown(Registry& registry, ComputedShadowTreeComponent& shadow);

  /**
   * Destroy every shadow tree instantiated on \p handle, if any.
   *
   * Call this before removing an entity's \ref ComputedShadowTreeComponent to force its shadow
   * trees to be regenerated. Removing the component on its own orphans the cloned entities: they
   * stay parented into the tree with nothing left recording them, so the next render instantiates
   * a second copy that draws on top of the first.
   *
   * @param handle The shadow host whose instances should be destroyed.
   */
  void teardownInstances(EntityHandle handle);

  /**
   * Destroy the shadow entities left over from hosts that were destroyed with their
   * \ref ComputedShadowTreeComponent, such as a removed shape that had a pattern fill.
   *
   * Call this once every remaining shadow tree has been torn down.
   *
   * @param registry The registry.
   */
  static void destroyOrphanedInstances(Registry& registry);

  /**
   * Create a new computed shadow tree instance, such as the shadow tree for a \ref xml_use element
   * or a \ref xml_pattern element.
   *
   * For \ref xml_pattern paint servers, there may be multiple shadow trees originating from the
   * same entity, for both a 'fill' and a 'stroke', so this component can hold multiple shadow trees
   * simultaneously.
   *
   * @param entity The entity to create the shadow tree for.
   * @param shadow The computed shadow tree component to populate.
   * @param branchType Determines which branch of the tree to attach to. There may be multiple
   * instances with a shadow tree, but only \ref ShadowBranchType::Main will be traversed in the
   * render tree.
   * @param lightTarget Target entity to reflect in the shadow tree.
   * @param href The value of the href attribute for the shadow tree, for diagnostics.
   * @param warningSink If provided, warnings will be added to this vector.
   * @returns The index of the offscreen shadow tree, if \p branchType is not the \ref
   * ShadowBranchType::Main branch. Returns \c std::nullopt if it is.
   */
  std::optional<size_t> populateInstance(EntityHandle entity, ComputedShadowTreeComponent& shadow,
                                         ShadowBranchType branchType, Entity lightTarget,
                                         const RcString& href, ParseWarningSink& warningSink);

private:
  Entity createShadowEntity(Registry& registry, ShadowBranchType branchType,
                            ComputedShadowTreeComponent::BranchStorage& storage, Entity lightTarget,
                            Entity shadowParent);

  Entity createShadowAndChildren(Registry& registry, ShadowBranchType branchType,
                                 ComputedShadowTreeComponent::BranchStorage& storage,
                                 RecursionGuard& guard, Entity shadowParent, Entity lightTarget,
                                 const std::set<Entity>& shadowHostParents,
                                 ParseWarningSink& warningSink);

private:
  /// Callback for sized element processing, may be nullptr
  ShadowSizedElementHandler sizedElementHandler_;
};

/**
 * Returns the root of the offscreen shadow tree in which \p entity is the instance of a referenced
 * \ref xml_pattern or \ref xml_marker, or `entt::null` if it is not one. SVG 2 keeps these
 * available for referencing even when their `display` is `none`.
 *
 * The instance of a pattern that another pattern uses as its `href` template counts too: it is a
 * child of the instance of that pattern. The instance that a \ref xml_use element creates does not
 * count, since it is part of the tree of that element.
 *
 * @param registry The registry.
 * @param entity Entity to check, which may be outside of any shadow tree.
 */
Entity ReferencedPatternOrMarkerRoot(const Registry& registry, Entity entity);

}  // namespace donner::svg::components
