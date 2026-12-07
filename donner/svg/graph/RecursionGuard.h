#pragma once
/// @file

#include <cassert>
#include <cstddef>
#include <unordered_set>

#include "donner/base/EcsRegistry.h"

namespace donner::svg {

/**
 * Helper to guard against recursion when evaluating references.
 *
 * This is used to prevent infinite recursion when reference hierarchies contain cycles.
 *
 * Usage:
 * ```
 * RecursionGuard guard;
 * Entity current = ...;
 * while (current) {
 *   Entity target = getTarget(current);
 *   if (guard.hasRecursion(target)) {
 *     break;
 *   }
 *
 *   guard.add(target);
 *   current = target;
 * }
 * ```
 *
 * There is also a shorthand when passing a \ref RecursionGuard as a parameter:
 * ```
 * void doSomething(Entity element, RecursionGuard guard) {
 *   Entity next = getNext(current);
 *   if (next != entt::null) {
 *     doSomething(next, guard.with(next));
 *   }
 * }
 * ```
 */
struct RecursionGuard {
  /// Test-only counters for verifying recursion-guard copy and mutation complexity.
  struct StatsForTesting {
    std::size_t copiedEntries = 0;  ///< Total set entries copied across copy operations.
    std::size_t addCount = 0;       ///< Number of entities added.
    std::size_t removeCount = 0;    ///< Number of entities removed.
  };

  /// Installs a thread-local \ref StatsForTesting collector for the lifetime of the scope.
  class [[nodiscard]] ScopedStatsForTesting {
  public:
    ScopedStatsForTesting() : previous_(activeStats()) { activeStats() = &stats_; }
    ~ScopedStatsForTesting() { activeStats() = previous_; }

    ScopedStatsForTesting(const ScopedStatsForTesting&) = delete;
    ScopedStatsForTesting& operator=(const ScopedStatsForTesting&) = delete;

    /// Collected statistics so far.
    const StatsForTesting& stats() const { return stats_; }

  private:
    StatsForTesting stats_;
    StatsForTesting* previous_;
  };

  /// RAII guard that adds an entity to a \ref RecursionGuard for the lifetime of the scope and
  /// removes it on destruction, allowing shared-guard traversal without copying the visited set.
  class [[nodiscard]] ScopedEntry {
  public:
    ScopedEntry(RecursionGuard& guard, Entity entity) : entity_(entity) {
      if (guard.tryAdd(entity_)) {
        guard_ = &guard;
      }
    }

    ~ScopedEntry() {
      if (guard_ != nullptr) {
        guard_->remove(entity_);
      }
    }

    ScopedEntry(const ScopedEntry&) = delete;
    ScopedEntry& operator=(const ScopedEntry&) = delete;

    ScopedEntry(ScopedEntry&& other) noexcept : guard_(other.guard_), entity_(other.entity_) {
      other.guard_ = nullptr;
    }

    ScopedEntry& operator=(ScopedEntry&&) = delete;

  private:
    RecursionGuard* guard_ = nullptr;
    Entity entity_;
  };

  /// Default constructor.
  RecursionGuard() = default;

  /// Copy constructor.
  RecursionGuard(const RecursionGuard& other) : entities_(other.entities_) {
    if (auto* stats = activeStats()) {
      stats->copiedEntries += entities_.size();
    }
  }

  /// Copy assignment operator.
  RecursionGuard& operator=(const RecursionGuard& other) {
    if (this != &other) {
      entities_ = other.entities_;
      if (auto* stats = activeStats()) {
        stats->copiedEntries += entities_.size();
      }
    }
    return *this;
  }

  /// Move constructor.
  RecursionGuard(RecursionGuard&&) noexcept = default;

  /// Move assignment operator.
  RecursionGuard& operator=(RecursionGuard&&) noexcept = default;

  /**
   * Returns true if this entity has been seen before, indicating a cycle has been detected.
   *
   * @param entity Entity to check.
   */
  bool hasRecursion(Entity entity) const { return (entities_.find(entity) != entities_.end()); }

  /**
   * Add the given entity to the set of entities that have been seen if it is not already present.
   *
   * @param entity Entity to add.
   * @return True if \p entity was inserted, or false if it was already present.
   */
  bool tryAdd(Entity entity) {
    const bool inserted = entities_.insert(entity).second;
    if (inserted) {
      if (auto* stats = activeStats()) {
        ++stats->addCount;
      }
    }
    return inserted;
  }

  /**
   * Add the given entity to the set of entities that have been seen.
   *
   * @param entity Entity to add.
   */
  void add(Entity entity) {
    [[maybe_unused]] const bool inserted = tryAdd(entity);
    assert(inserted && "New element must be inserted");
  }

  /**
   * Remove an entity previously added via \ref add or \ref tryAdd.
   *
   * @param entity Entity to remove.
   */
  void remove(Entity entity) {
    const std::size_t erased = entities_.erase(entity);
    assert(erased == 1 && "Removed element must be present");
    if (erased == 1) {
      if (auto* stats = activeStats()) {
        ++stats->removeCount;
      }
    }
  }

  /**
   * Add \p entity to the set of active entities for the lifetime of the returned \ref ScopedEntry.
   *
   * @param entity Entity to add.
   */
  ScopedEntry scoped(Entity entity) { return ScopedEntry(*this, entity); }

  /**
   * Create a new \ref RecursionGuard with the given entity added to the set of entities that have
   * been seen.
   *
   * @param entity Entity to add.
   */
  RecursionGuard with(Entity entity) const {
    RecursionGuard result = *this;
    result.add(entity);
    return result;
  }

private:
  static StatsForTesting*& activeStats() {
    static thread_local StatsForTesting* stats = nullptr;
    return stats;
  }

  /// Set of entities that have been seen.
  std::unordered_set<Entity> entities_;
};

}  // namespace donner::svg
