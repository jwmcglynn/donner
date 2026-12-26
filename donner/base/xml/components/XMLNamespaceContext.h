#pragma once
/// @file

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <unordered_map>
#include <utility>
#include <vector>

#include "donner/base/EcsRegistry.h"
#include "donner/base/Mutex.h"
#include "donner/base/RcString.h"
#include "donner/base/SmallVector.h"
#include "donner/base/Utils.h"
#include "donner/base/VectorMap.h"
#include "donner/base/xml/XMLQualifiedName.h"
#include "donner/base/xml/components/AttributesComponent.h"
#include "donner/base/xml/components/TreeComponent.h"
#include "donner/base/xml/components/XMLDocumentContext.h"

namespace donner::xml::components {

/// Standard XML namespace URI bound to the reserved `xml` prefix.
inline constexpr std::string_view kXmlNamespaceUri = "http://www.w3.org/XML/1998/namespace";
/// Standard XML Namespaces URI reserved for the `xmlns` prefix.
inline constexpr std::string_view kXmlnsNamespaceUri = "http://www.w3.org/2000/xmlns/";
/// Standard XLink namespace URI.
inline constexpr std::string_view kXLinkNamespaceUri = "http://www.w3.org/1999/xlink";
/// Standard SVG namespace URI.
inline constexpr std::string_view kSvgNamespaceUri = "http://www.w3.org/2000/svg";

/**
 * Manages XML namespace state for a document.
 *
 * Access via the \c Registry::ctx API:
 * ```
 * XMLNamespaceContext& context = registry.ctx().get<XMLNamespaceContext>();
 * ```
 *
 * Lookups may run on several threads that share read access to the document. They fill a cache, so
 * a lock guards this class's state. Changes to declarations or to the tree need exclusive access to
 * the document, like any other write.
 */
class XMLNamespaceContext {
public:
  /// Maximum aggregate prefix bindings retained across cached namespace-scope maps.
  static constexpr std::size_t kMaximumCachedScopeBindings = 64 * 1024;

  /**
   * Constructor, this should only be called once to construct on the given \ref Registry, with
   * `registry.ctx().emplace<XMLNamespaceContext>(registry)`.
   *
   * To use this class, access it via the \c Registry::ctx API.
   * ```
   * XMLNamespaceContext& context = registry.ctx().get<XMLNamespaceContext>();
   * ```
   *
   * @param registry Underlying registry for the document.
   * @param maximumCachedScopeBindings Maximum prefix bindings retained across cached scopes.
   */
  explicit XMLNamespaceContext(Registry& registry,
                               std::size_t maximumCachedScopeBindings = kMaximumCachedScopeBindings)
      : maximumCachedScopeBindings_(maximumCachedScopeBindings) {
    registry.on_destroy<donner::components::AttributesComponent>()
        .connect<&XMLNamespaceContext::onEntityDestroy>(*this);
  }

  /**
   * Add a namespace override for the given entity. If the attribute has changed this may be called
   * again with the same name but different URI.
   *
   * @param entity Entity to add the namespace override for.
   * @param name Namespace attribute to override.
   * @param uri Namespace URI to use for the prefix.
   */
  void addNamespaceOverride(Entity entity, const XMLQualifiedName& name, const RcString& uri) {
    const std::optional<RcString> prefix = ToNamespacePrefix(name);
    assert(prefix.has_value() && "Not a namespace declaration attribute");
    if (!prefix.has_value()) {
      return;
    }

    const LockGuard lock(mutex_);
    declarations_[entity].insertOrAssign(prefix.value(), uri);
    recordDeclarationMutationLookup(entity);
    invalidateScopes();
  }

  /**
   * Removes a namespace override for the given entity.
   *
   * @param entity Entity to remove the namespace override for.
   * @param name Namespace attribute to remove.
   */
  void removeNamespaceOverride(Entity entity, const XMLQualifiedName& name) {
    const std::optional<RcString> prefix = ToNamespacePrefix(name);
    assert(prefix.has_value() && "Not a namespace declaration attribute");
    if (!prefix.has_value()) {
      return;
    }

    const LockGuard lock(mutex_);
    recordDeclarationMutationLookup(entity);
    if (auto it = declarations_.find(entity); it != declarations_.end()) {
      it->second.erase(prefix.value());
      if (it->second.empty()) {
        declarations_.erase(it);
      }
    }

    invalidateScopes();
  }

  /**
   * Get the URI for the given namespace prefix.
   *
   * Resolved scopes are cached, so the first lookup below an element pays for the ancestor walk
   * and later ones are a map lookup. Safe to call from several threads that share read access to
   * the document. The reserved `xml` prefix resolves implicitly to
   * `http://www.w3.org/XML/1998/namespace` when no override is declared.
   *
   * @param registry Registry to use for the lookup.
   * @param entity Entity to get the namespace URI for.
   * @param prefix Namespace prefix to get the URI for.
   * @return The URI for the given namespace prefix, or \c std::nullopt if the prefix is not found.
   */
  std::optional<RcString> getNamespaceUri(const Registry& registry, Entity entity,
                                          const RcString& prefix) const {
    const LockGuard lock(mutex_);
    if (scopeCacheRejected_) {
      if (auto uri = resolveNamespaceUriUncached(registry, entity, prefix)) {
        return uri;
      }
      return prefix == "xml" ? std::make_optional(RcString(kXmlNamespaceUri)) : std::nullopt;
    }

    const ScopeMap& scope = resolveScope(registry, entity)->bindings;

    // Cache admission can fail while resolving this lookup. Falling back to a direct ancestor
    // walk preserves namespace semantics without retaining another amplified scope map.
    if (scopeCacheRejected_) {
      if (auto uri = resolveNamespaceUriUncached(registry, entity, prefix)) {
        return uri;
      }
      return prefix == "xml" ? std::make_optional(RcString(kXmlNamespaceUri)) : std::nullopt;
    }

    if (const auto* match = scope.find(prefix); match != scope.end()) {
      return match->second;
    }

    if (prefix == "xml") {
      return RcString(kXmlNamespaceUri);
    }

    return std::nullopt;
  }

  /**
   * Drop cached namespace scopes for a subtree that was just attached or detached.
   *
   * An element's in-scope namespaces come from its ancestors, so re-parenting a node can change
   * which declarations apply to it and to everything below it, and nothing else. Registries
   * without an \ref XMLNamespaceContext are ignored.
   *
   * @param registry Registry whose tree changed.
   * @param entity Root of the subtree that moved.
   */
  static void InvalidateScopesForTreeChange(Registry& registry, Entity entity) {
    if (registry.ctx().contains<XMLNamespaceContext>()) {
      registry.ctx().get<XMLNamespaceContext>().invalidateSubtreeScopes(registry, entity);
    }
  }

  /// Number of entities whose scope has been computed from their ancestors, which only happens
  /// when the entity has no cached scope. Lets a test tell a cache hit from a recomputation.
  [[nodiscard]] std::uint64_t scopeResolutionCountForTesting() const {
    const LockGuard lock(mutex_);
    return scopeResolutionCount_;
  }

  /// Cached-scope entries examined by scope cache lookups so far, so a test can check that the
  /// lookup cost per element does not grow with the document.
  [[nodiscard]] std::uint64_t scopeCacheProbesForTesting() const {
    const LockGuard lock(mutex_);
    return scopeCacheProbes_;
  }

  /// Scope-cache entries and binding records examined while invalidating or destroying entities,
  /// so a test can check that tree removals and entity destruction do not scan the whole cache.
  [[nodiscard]] std::uint64_t scopeMaintenanceWorkForTesting() const {
    const LockGuard lock(mutex_);
    return scopeMaintenanceWork_;
  }

  /// Number of unique prefix bindings retained by cached scope maps.
  [[nodiscard]] std::size_t cachedScopeBindingsForTesting() const {
    const LockGuard lock(mutex_);
    return cachedScopeBindings_;
  }

  /// True after namespace-scope cache admission exceeded its aggregate bound.
  [[nodiscard]] bool scopeCacheRejectedForTesting() const {
    const LockGuard lock(mutex_);
    return scopeCacheRejected_;
  }

private:
  /// Namespace declarations made by a single element, mapping prefix to URI. The default
  /// namespace (`xmlns="..."`) uses an empty prefix.
  using DeclarationMap = VectorMap<RcString, RcString>;

  /// Every prefix in scope for an element: its own declarations layered over its ancestors'.
  using ScopeMap = DeclarationMap;

  /// Shared scope bindings paired with the number of \ref scopeCache_ entries referencing them.
  struct CachedScope {
    ScopeMap bindings;
    std::size_t activeCacheRefs = 0;
  };

  /// Map the `xmlns` or `xmlns:prefix` attribute name to the prefix it declares, or
  /// `std::nullopt` if the name is not a namespace declaration.
  static std::optional<RcString> ToNamespacePrefix(const XMLQualifiedName& name) {
    if (name.namespacePrefix.empty() && name.name == "xmlns") {
      // Default namespace declaration
      return RcString("");
    } else if (name.namespacePrefix == "xmlns") {
      // Namespace declaration with prefix
      return name.name;
    }

    return std::nullopt;
  }

  /// The scope used by elements with no namespace declarations anywhere above them. Its empty
  /// bindings map is never mutated or reference-counted, so sharing it statically is thread-safe.
  static const std::shared_ptr<CachedScope>& EmptyScope() {
    static const std::shared_ptr<CachedScope> kEmpty = std::make_shared<CachedScope>();
    return kEmpty;
  }

  /** Resolve one prefix without materializing an in-scope namespace map. */
  std::optional<RcString> resolveNamespaceUriUncached(const Registry& registry, Entity entity,
                                                      const RcString& prefix) const
      DONNER_REQUIRES(mutex_) {
    std::uint64_t maximumNodes = XMLDocumentContext::kDefaultMaximumSourceEditTreeNodes;
    if (const auto* documentContext = registry.ctx().find<XMLDocumentContext>()) {
      maximumNodes = documentContext->maximumSourceEditTreeNodes;
    }

    // One extra step permits the synthetic XML document root after every bounded tree node.
    std::uint64_t remaining =
        maximumNodes == std::numeric_limits<std::uint64_t>::max() ? maximumNodes : maximumNodes + 1;
    Entity current = entity;
    while (current != entt::null && remaining > 0) {
      if (const auto* declarations = findDeclarations(current)) {
        if (const auto* match = declarations->find(prefix); match != declarations->end()) {
          return match->second;
        }
      }

      if (const auto* tree = registry.try_get<donner::components::TreeComponent>(current)) {
        current = tree->parent();
      } else {
        current = entt::null;
      }
      --remaining;
    }
    return std::nullopt;
  }

  /**
   * Return every prefix in scope for \p entity, computing and caching it if needed.
   *
   * Resolving walks up to the nearest ancestor that already has a cached scope and then extends
   * it downwards, so a document costs one ancestor walk in total rather than one per lookup.
   *
   * @param registry Registry to use for the lookup.
   * @param entity Entity to resolve the scope for.
   * @return Reference into this object's scope cache, valid until the cache next changes.
   */
  const std::shared_ptr<CachedScope>& resolveScope(const Registry& registry,
                                                   Entity entity) const UTILS_LIFETIME_BOUND
      DONNER_REQUIRES(mutex_) {
    if (entity == entt::null || scopeCacheRejected_) {
      return EmptyScope();
    }

    // Walk up until we reach a cached scope or run out of ancestors.
    SmallVector<Entity, 8> pending;
    const std::shared_ptr<CachedScope>* nearestCached = &EmptyScope();

    Entity current = entity;
    while (current != entt::null) {
      if (const auto* cachedScope = findCachedScope(current)) {
        nearestCached = cachedScope;
        break;
      }

      pending.push_back(current);
      if (const auto* tree = registry.try_get<donner::components::TreeComponent>(current)) {
        current = tree->parent();
      } else {
        current = entt::null;
      }
    }

    if (pending.empty()) {
      return *nearestCached;
    }

    // Extend that scope back down towards `entity`, caching each level on the way.
    std::shared_ptr<CachedScope> scope = *nearestCached;
    for (size_t i = pending.size(); i > 0; --i) {
      const Entity pendingEntity = pending[i - 1];
      scope = extendScope(registry, pendingEntity, std::move(scope));
      if (scopeCacheRejected_) {
        return EmptyScope();
      }
      cacheEntityScope(pendingEntity, scope);
      ++scopeResolutionCount_;
    }

    const auto* cached = findCachedScope(entity);
    return cached != nullptr ? *cached : EmptyScope();
  }

  /// The cached scope for \p entity, or null if none is cached.
  const std::shared_ptr<CachedScope>* findCachedScope(Entity entity) const UTILS_LIFETIME_BOUND
      DONNER_REQUIRES(mutex_) {
    if (scopeCache_.bucket_count() != 0) {
      scopeCacheProbes_ += scopeCache_.bucket_size(scopeCache_.bucket(entity));
    }
    const auto it = scopeCache_.find(entity);
    return it != scopeCache_.end() ? &it->second : nullptr;
  }

  const DeclarationMap* findDeclarations(Entity entity) const UTILS_LIFETIME_BOUND
      DONNER_REQUIRES(mutex_) {
    if (declarations_.bucket_count() != 0) {
      scopeCacheProbes_ += declarations_.bucket_size(declarations_.bucket(entity));
    }
    const auto it = declarations_.find(entity);
    return it != declarations_.end() ? &it->second : nullptr;
  }

  void recordDeclarationMutationLookup(Entity entity) const DONNER_REQUIRES(mutex_) {
    if (declarations_.bucket_count() != 0) {
      scopeMaintenanceWork_ +=
          std::max<std::size_t>(1, declarations_.bucket_size(declarations_.bucket(entity)));
    }
  }

  void acquireScopeRef(const std::shared_ptr<CachedScope>& scope) const DONNER_REQUIRES(mutex_) {
    if (scope && !scope->bindings.empty()) {
      if (scope->activeCacheRefs == 0) {
        cachedScopeBindings_ += scope->bindings.size();
      }
      ++scope->activeCacheRefs;
    }
  }

  void releaseScopeRef(const std::shared_ptr<CachedScope>& scope) const DONNER_REQUIRES(mutex_) {
    if (scope && !scope->bindings.empty()) {
      assert(scope->activeCacheRefs > 0);
      --scope->activeCacheRefs;
      if (scope->activeCacheRefs == 0) {
        assert(cachedScopeBindings_ >= scope->bindings.size());
        cachedScopeBindings_ -= scope->bindings.size();
      }
    }
  }

  void cacheEntityScope(Entity entity, std::shared_ptr<CachedScope> scope) const
      DONNER_REQUIRES(mutex_) {
    auto [it, inserted] = scopeCache_.try_emplace(entity, nullptr);
    if (!inserted && it->second == scope) {
      return;
    }
    if (!inserted) {
      releaseScopeRef(it->second);
    }
    acquireScopeRef(scope);
    it->second = std::move(scope);
  }

  bool eraseCachedScope(Entity entity) DONNER_REQUIRES(mutex_) {
    if (scopeCache_.empty()) {
      return false;
    }
    if (scopeCache_.bucket_count() != 0) {
      scopeMaintenanceWork_ +=
          std::max<std::size_t>(1, scopeCache_.bucket_size(scopeCache_.bucket(entity)));
    }
    const auto it = scopeCache_.find(entity);
    if (it == scopeCache_.end()) {
      return false;
    }
    releaseScopeRef(it->second);
    scopeCache_.erase(it);
    return true;
  }

  void clearScopeCache() const DONNER_REQUIRES(mutex_) {
    for (auto& [entity, scope] : scopeCache_) {
      (void)entity;
      if (scope && !scope->bindings.empty()) {
        scope->activeCacheRefs = 0;
      }
    }
    scopeCache_.clear();
    cachedScopeBindings_ = 0;
  }

  /**
   * Layer \p entity's own namespace declarations over \p parentScope.
   *
   * Elements that declare nothing share the parent's scope instead of copying it, so a document
   * that declares `xmlns` only on the root holds a single map.
   *
   * @param registry Registry to use for the lookup.
   * @param entity Entity whose declarations are applied.
   * @param parentScope Scope inherited from the entity's ancestors.
   */
  std::shared_ptr<CachedScope> extendScope(const Registry& registry, Entity entity,
                                           std::shared_ptr<CachedScope> parentScope) const
      DONNER_REQUIRES(mutex_) {
    const auto* attributes = registry.try_get<donner::components::AttributesComponent>(entity);
    if (attributes == nullptr || !attributes->hasNamespaceOverrides()) {
      return parentScope;
    }

    const auto* declarations = findDeclarations(entity);
    if (declarations == nullptr || declarations->empty()) {
      return parentScope;
    }

    const std::size_t parentSize = parentScope->bindings.size();
    if (parentSize > maximumCachedScopeBindings_ - cachedScopeBindings_ ||
        declarations->size() > maximumCachedScopeBindings_ - cachedScopeBindings_ - parentSize) {
      clearScopeCache();
      scopeCacheRejected_ = true;
      return EmptyScope();
    }

    auto extended = std::make_shared<CachedScope>();
    extended->bindings = parentScope->bindings;
    for (const auto& [prefix, uri] : *declarations) {
      extended->bindings.insertOrAssign(prefix, uri);
    }

    if (extended->bindings.size() > maximumCachedScopeBindings_ - cachedScopeBindings_) {
      clearScopeCache();
      scopeCacheRejected_ = true;
      return EmptyScope();
    }

    return extended;
  }

  /// Drop all cached scopes, after a declaration change that may apply anywhere below the
  /// declaring element.
  void invalidateScopes() DONNER_REQUIRES(mutex_) {
    clearScopeCache();
    scopeCacheRejected_ = false;
  }

  /// Drop cached scopes for \p entity and everything below it.
  void invalidateSubtreeScopes(Registry& registry, Entity entity) {
    const LockGuard lock(mutex_);
    if (scopeCache_.empty()) {
      return;
    }

    SmallVector<Entity, 16> stack;
    stack.push_back(entity);

    while (!stack.empty()) {
      const Entity current = stack.back();
      stack.pop_back();
      eraseCachedScope(current);

      if (const auto* tree = registry.try_get<donner::components::TreeComponent>(current)) {
        for (Entity child = tree->firstChild(); child != entt::null;) {
          stack.push_back(child);
          child = registry.get<donner::components::TreeComponent>(child).nextSibling();
        }
      }
    }
  }

  /// Called when an entity is destroyed.
  void onEntityDestroy(Registry& registry, Entity entity) {
    const LockGuard lock(mutex_);
    eraseCachedScope(entity);

    const auto& attributes = registry.get<donner::components::AttributesComponent>(entity);
    if (attributes.hasNamespaceOverrides()) {
      recordDeclarationMutationLookup(entity);
      declarations_.erase(entity);
      invalidateScopes();
    }
  }

  /// Guards the declarations, the cache and the counters, because lookups fill the cache.
  mutable Mutex mutex_;

  /// Namespace declarations made by each element that has any.
  std::unordered_map<Entity, DeclarationMap> declarations_ DONNER_GUARDED_BY(mutex_);

  /**
   * Resolved scopes, rebuilt on demand after any declaration or tree-structure change.
   *
   * Entries are keyed by entity and evicted three ways: a tree change drops the moved subtree, a
   * declaration change drops everything, and destroying an entity's AttributesComponent drops
   * that entity. The last one does not cover an ancestor that never had an AttributesComponent
   * (it is only added when an attribute is set), so such an entry can outlive its entity. That
   * is safe rather than merely unlikely: removing a node from the tree already drops its
   * subtree, and entt bumps an entity's version when the id is released, so a recycled id is a
   * different key and can never hit a stale entry. It holds one entry per element, so lookups
   * must not scan it.
   */
  mutable std::unordered_map<Entity, std::shared_ptr<CachedScope>> scopeCache_
      DONNER_GUARDED_BY(mutex_);

  const std::size_t maximumCachedScopeBindings_;
  mutable std::size_t cachedScopeBindings_ DONNER_GUARDED_BY(mutex_) = 0;
  mutable bool scopeCacheRejected_ DONNER_GUARDED_BY(mutex_) = false;

  /// Counts entities whose scope was computed rather than read from \ref scopeCache_.
  mutable std::uint64_t scopeResolutionCount_ DONNER_GUARDED_BY(mutex_) = 0;

  /// Counts cached-scope entries examined by \ref findCachedScope.
  mutable std::uint64_t scopeCacheProbes_ DONNER_GUARDED_BY(mutex_) = 0;

  /// Counts scope-cache entries and binding records examined during scope invalidation/destruction.
  mutable std::uint64_t scopeMaintenanceWork_ DONNER_GUARDED_BY(mutex_) = 0;
};

/// Returns true if \p name is an attribute named \p localName bound to the XLink namespace URI
/// (`http://www.w3.org/1999/xlink`) on \p entity.
inline bool IsXLinkAttribute(const Registry& registry, Entity entity,
                             const XMLQualifiedNameRef& name, std::string_view localName) {
  if (name.namespacePrefix.empty() || name.namespacePrefix == "xmlns" || name.name != localName) {
    return false;
  }
  const auto* nsCtx = registry.ctx().find<XMLNamespaceContext>();
  return nsCtx != nullptr &&
         nsCtx->getNamespaceUri(registry, entity, RcString(name.namespacePrefix)) ==
             kXLinkNamespaceUri;
}

/// Returns the qualified name of the attribute named \p localName bound to the XLink namespace URI
/// on \p entity, regardless of its prefix, or `std::nullopt` if none is present.
inline std::optional<XMLQualifiedName> FindXLinkAttributeName(
    const Registry& registry, Entity entity,
    const donner::components::AttributesComponent& attributes, std::string_view localName) {
  const auto* nsCtx = registry.ctx().find<XMLNamespaceContext>();
  if (!nsCtx) {
    return std::nullopt;
  }
  const XMLQualifiedNameRef canonical("xlink", localName);
  if (attributes.hasAttribute(canonical) &&
      nsCtx->getNamespaceUri(registry, entity, RcString("xlink")) == kXLinkNamespaceUri) {
    return XMLQualifiedName(RcString("xlink"), RcString(localName));
  }
  for (const XMLQualifiedNameRef& attrName : attributes.attributes()) {
    if (attrName.name == localName && !attrName.namespacePrefix.empty() &&
        attrName.namespacePrefix != "xmlns" && attrName != canonical &&
        nsCtx->getNamespaceUri(registry, entity, RcString(attrName.namespacePrefix)) ==
            kXLinkNamespaceUri) {
      return XMLQualifiedName(RcString(attrName.namespacePrefix), RcString(attrName.name));
    }
  }
  return std::nullopt;
}

/// Returns the value of an attribute named \p localName bound to the XLink namespace URI on
/// \p entity, regardless of its prefix, or `std::nullopt` if none is present.
inline std::optional<RcString> FindXLinkAttribute(
    const Registry& registry, Entity entity,
    const donner::components::AttributesComponent& attributes, std::string_view localName) {
  if (const auto name = FindXLinkAttributeName(registry, entity, attributes, localName)) {
    return attributes.getAttribute(*name);
  }
  return std::nullopt;
}

}  // namespace donner::xml::components
