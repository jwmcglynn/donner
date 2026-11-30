#pragma once
/// @file

#include <concepts>
#include <cstddef>
#include <functional>
#include <span>
#include <utility>

#include "donner/base/Utils.h"
#include "donner/base/VectorMap.h"

namespace donner {

/**
 * Compact unsorted set backed by a single contiguous array with linear lookup and shared
 * out-of-line buffer growth.
 *
 * Designed for small-to-medium internal sets where binary size and cache locality matter more than
 * asymptotic O(1) hashing or sorted iteration. Supports transparent heterogeneous lookup when
 * \p KeyEqual is transparent (the default `std::equal_to<>`).
 *
 * @tparam Key Stored element type.
 * @tparam KeyEqual Equality predicate used to compare elements.
 */
template <typename Key, typename KeyEqual = std::equal_to<>>
class VectorSet {
public:
  using key_type = Key;
  using value_type = Key;
  using size_type = std::size_t;
  using iterator = const Key*;
  using const_iterator = const Key*;

  /// Constructs an empty set.
  VectorSet() noexcept = default;

  /// Returns true when the set contains no elements.
  [[nodiscard]] bool empty() const noexcept { return storage_.empty(); }

  /// Returns the number of elements in the set.
  [[nodiscard]] size_type size() const noexcept { return storage_.size(); }

  /// Returns the currently allocated element capacity.
  [[nodiscard]] size_type capacity() const noexcept { return storage_.capacity(); }

  /// Reserves storage for at least \p minCapacity elements.
  /// @param minCapacity Minimum number of elements to reserve.
  void reserve(size_type minCapacity) { storage_.reserve(minCapacity); }

  /// Removes all elements while retaining allocated capacity.
  void clear() noexcept { storage_.clear(); }

  /// Returns a const iterator to the first element.
  const_iterator begin() const noexcept UTILS_LIFETIME_BOUND { return storage_.begin(); }
  /// Returns a const iterator to the first element.
  const_iterator cbegin() const noexcept UTILS_LIFETIME_BOUND { return storage_.begin(); }

  /// Returns a const iterator past the last element.
  const_iterator end() const noexcept UTILS_LIFETIME_BOUND { return storage_.end(); }
  /// Returns a const iterator past the last element.
  const_iterator cend() const noexcept UTILS_LIFETIME_BOUND { return storage_.end(); }

  /// Returns a read-only span over the contiguous element array.
  [[nodiscard]] std::span<const Key> values() const noexcept UTILS_LIFETIME_BOUND {
    return {storage_.begin(), storage_.size()};
  }

  /**
   * Finds the element matching \p key.
   *
   * @tparam K Key or transparent lookup key type.
   * @param key Key to search for.
   * @return Const iterator to the matching element, or \ref end() if not found.
   */
  template <typename K>
    requires requires(const KeyEqual& eq, const Key& a, const K& b) {
      { eq(a, b) } -> std::convertible_to<bool>;
    }
  const_iterator find(const K& key) const noexcept UTILS_LIFETIME_BOUND {
    for (const_iterator it = begin(), finish = end(); it != finish; ++it) {
      if (keyEqual_(*it, key)) {
        return it;
      }
    }
    return end();
  }

  /**
   * Returns true if \p key is present in the set.
   *
   * @tparam K Key or transparent lookup key type.
   * @param key Key to search for.
   */
  template <typename K>
    requires requires(const KeyEqual& eq, const Key& a, const K& b) {
      { eq(a, b) } -> std::convertible_to<bool>;
    }
  [[nodiscard]] bool contains(const K& key) const noexcept {
    return find(key) != end();
  }

  /**
   * Inserts \p value if it is not already present.
   *
   * @param value Element to insert.
   * @return `true` if inserted, `false` if an equal element was already present.
   */
  bool insert(const Key& value) {
    if (contains(value)) {
      return false;
    }
    storage_.emplaceBack(value);
    return true;
  }

  /**
   * Move-inserts \p value if it is not already present.
   *
   * @param value Element to move-insert.
   * @return `true` if inserted, `false` if an equal element was already present.
   */
  bool insert(Key&& value) {
    if (contains(value)) {
      return false;
    }
    storage_.emplaceBack(std::move(value));
    return true;
  }

  /**
   * Removes the element matching \p key in O(1) by moving the back element into its slot.
   * Does not preserve relative element order.
   *
   * @tparam K Key or transparent lookup key type.
   * @param key Key to remove.
   * @return `true` if an element was removed, `false` if not found.
   */
  template <typename K>
    requires requires(const KeyEqual& eq, const Key& a, const K& b) {
      { eq(a, b) } -> std::convertible_to<bool>;
    }
  bool erase(const K& key) noexcept {
    for (Key *it = storage_.begin(), *finish = storage_.end(); it != finish; ++it) {
      if (keyEqual_(*it, key)) {
        storage_.eraseUnsorted(it);
        return true;
      }
    }
    return false;
  }

  /**
   * Removes the element matching \p key while preserving the relative order of remaining elements.
   *
   * @tparam K Key or transparent lookup key type.
   * @param key Key to remove.
   * @return `true` if an element was removed, `false` if not found.
   */
  template <typename K>
    requires requires(const KeyEqual& eq, const Key& a, const K& b) {
      { eq(a, b) } -> std::convertible_to<bool>;
    }
  bool eraseOrdered(const K& key) noexcept {
    for (Key *it = storage_.begin(), *finish = storage_.end(); it != finish; ++it) {
      if (keyEqual_(*it, key)) {
        storage_.eraseOrdered(it);
        return true;
      }
    }
    return false;
  }

  /**
   * Removes all elements for which \p pred returns `true`, preserving relative order.
   *
   * @tparam Pred Predicate callable with `const Key&`.
   * @param pred Predicate returning `true` for elements to remove.
   * @return Number of removed elements.
   */
  template <typename Pred>
  size_type eraseIf(Pred&& pred) {
    return storage_.eraseIf(std::forward<Pred>(pred));
  }

private:
  detail::TypedVectorStorage<Key> storage_;
  [[no_unique_address]] KeyEqual keyEqual_{};
};

}  // namespace donner
