#pragma once
/// @file

#include <concepts>
#include <cstddef>
#include <functional>
#include <memory>
#include <new>
#include <span>
#include <tuple>
#include <type_traits>
#include <utility>

#include "donner/base/Utils.h"

namespace donner {

namespace detail {

/// Relocates \p count initialized elements from \p src to uninitialized \p dst and destroys \p src.
using VectorRelocateFn = void (*)(void* dst, void* src, std::size_t count) noexcept;

/// Destroys \p count initialized elements starting at \p data.
using VectorDestroyFn = void (*)(void* data, std::size_t count) noexcept;

/**
 * Out-of-line type-erased buffer growth shared across all \ref VectorMap and \ref VectorSet
 * instantiations to avoid per-type `std::vector` reallocation codegen.
 *
 * @param data Pointer to the current element buffer, updated to the newly allocated buffer.
 * @param size Number of live elements in \p data.
 * @param capacity Current element capacity, updated to the new capacity.
 * @param minCapacity Minimum required element capacity.
 * @param elemSize `sizeof(T)` of the element type.
 * @param elemAlign `alignof(T)` of the element type.
 * @param relocate Relocation thunk, or `nullptr` for trivially copyable types (`std::memcpy`).
 */
void GrowVectorBuffer(void*& data, std::size_t size, std::size_t& capacity, std::size_t minCapacity,
                      std::size_t elemSize, std::size_t elemAlign, VectorRelocateFn relocate);

/**
 * Out-of-line type-erased element destruction and buffer deallocation shared across all
 * \ref VectorMap and \ref VectorSet instantiations.
 *
 * @param data Pointer to the element buffer, reset to `nullptr`.
 * @param size Number of live elements, reset to `0`.
 * @param capacity Current element capacity, reset to `0`.
 * @param elemAlign `alignof(T)` of the element type.
 * @param destroy Destruction thunk, or `nullptr` for trivially destructible types.
 */
void FreeVectorBuffer(void*& data, std::size_t& size, std::size_t& capacity, std::size_t elemAlign,
                      VectorDestroyFn destroy) noexcept;

template <typename T>
void RelocateVectorElements(void* dst, void* src, std::size_t count) noexcept {
  T* source = static_cast<T*>(src);
  std::uninitialized_move_n(source, count, static_cast<T*>(dst));
  std::destroy_n(source, count);
}

template <typename T>
void DestroyVectorElements(void* data, std::size_t count) noexcept {
  std::destroy_n(static_cast<T*>(data), count);
}

/**
 * Minimal typed contiguous storage backed by \ref GrowVectorBuffer and \ref FreeVectorBuffer.
 *
 * @tparam T Stored element type.
 */
template <typename T>
class TypedVectorStorage {
public:
  TypedVectorStorage() noexcept = default;

  ~TypedVectorStorage() noexcept {
    if (data_ != nullptr) {
      FreeVectorBuffer(data_, size_, capacity_, alignof(T), kDestroyFn);
    }
  }

  TypedVectorStorage(const TypedVectorStorage& other)
    requires std::is_copy_constructible_v<T>
  {
    if (other.size_ > 0) {
      reserve(other.size_);
      std::uninitialized_copy_n(other.begin(), other.size_, begin());
      size_ = other.size_;
    }
  }

  TypedVectorStorage& operator=(const TypedVectorStorage& other)
    requires std::is_copy_constructible_v<T>
  {
    if (this == &other) {
      return *this;
    }
    clear();
    if (other.size_ > 0) {
      reserve(other.size_);
      std::uninitialized_copy_n(other.begin(), other.size_, begin());
      size_ = other.size_;
    }
    return *this;
  }

  TypedVectorStorage(TypedVectorStorage&& other) noexcept
      : data_(std::exchange(other.data_, nullptr)),
        size_(std::exchange(other.size_, 0)),
        capacity_(std::exchange(other.capacity_, 0)) {}

  TypedVectorStorage& operator=(TypedVectorStorage&& other) noexcept {
    if (this != &other) {
      if (data_ != nullptr) {
        FreeVectorBuffer(data_, size_, capacity_, alignof(T), kDestroyFn);
      }
      data_ = std::exchange(other.data_, nullptr);
      size_ = std::exchange(other.size_, 0);
      capacity_ = std::exchange(other.capacity_, 0);
    }
    return *this;
  }

  [[nodiscard]] bool empty() const noexcept { return size_ == 0; }
  [[nodiscard]] std::size_t size() const noexcept { return size_; }
  [[nodiscard]] std::size_t capacity() const noexcept { return capacity_; }

  T* begin() noexcept UTILS_LIFETIME_BOUND { return static_cast<T*>(data_); }
  const T* begin() const noexcept UTILS_LIFETIME_BOUND { return static_cast<const T*>(data_); }
  T* end() noexcept UTILS_LIFETIME_BOUND { return static_cast<T*>(data_) + size_; }
  const T* end() const noexcept UTILS_LIFETIME_BOUND {
    return static_cast<const T*>(data_) + size_;
  }

  T& back() noexcept UTILS_LIFETIME_BOUND { return *(end() - 1); }
  const T& back() const noexcept UTILS_LIFETIME_BOUND { return *(end() - 1); }

  void reserve(std::size_t minCapacity) {
    if (minCapacity > capacity_) {
      GrowVectorBuffer(data_, size_, capacity_, minCapacity, sizeof(T), alignof(T), kRelocateFn);
    }
  }

  template <typename... Args>
  T& emplaceBack(Args&&... args) UTILS_LIFETIME_BOUND {
    if (UTILS_PREDICT_FALSE(size_ == capacity_)) {
      GrowVectorBuffer(data_, size_, capacity_, size_ + 1, sizeof(T), alignof(T), kRelocateFn);
    }
    T* slot = end();
    std::construct_at(slot, std::forward<Args>(args)...);
    ++size_;
    return *slot;
  }

  void popBack() noexcept {
    --size_;
    if constexpr (!std::is_trivially_destructible_v<T>) {
      std::destroy_at(end());
    }
  }

  void clear() noexcept {
    if constexpr (!std::is_trivially_destructible_v<T>) {
      std::destroy_n(begin(), size_);
    }
    size_ = 0;
  }

  T* eraseUnsorted(T* pos) noexcept UTILS_LIFETIME_BOUND {
    T* last = end() - 1;
    if (pos != last) {
      *pos = std::move(*last);
    }
    popBack();
    return pos;
  }

  T* eraseOrdered(T* pos) noexcept UTILS_LIFETIME_BOUND {
    T* last = end();
    for (T* it = pos + 1; it != last; ++it) {
      *(it - 1) = std::move(*it);
    }
    popBack();
    return pos;
  }

  template <typename Pred>
  std::size_t eraseIf(Pred&& pred) {
    T* write = begin();
    T* const finish = end();
    for (T* read = write; read != finish; ++read) {
      if (!pred(*read)) {
        if (write != read) {
          *write = std::move(*read);
        }
        ++write;
      }
    }
    const std::size_t removed = static_cast<std::size_t>(finish - write);
    if constexpr (!std::is_trivially_destructible_v<T>) {
      std::destroy(write, finish);
    }
    size_ -= removed;
    return removed;
  }

private:
  static constexpr VectorRelocateFn kRelocateFn =
      std::is_trivially_copyable_v<T> ? nullptr : &RelocateVectorElements<T>;
  static constexpr VectorDestroyFn kDestroyFn =
      std::is_trivially_destructible_v<T> ? nullptr : &DestroyVectorElements<T>;

  void* data_ = nullptr;
  std::size_t size_ = 0;
  std::size_t capacity_ = 0;
};

}  // namespace detail

/**
 * Compact unsorted associative map backed by a single contiguous array with linear lookup and
 * shared out-of-line buffer growth.
 *
 * Designed for small-to-medium internal maps where binary size and cache locality matter more than
 * asymptotic O(1) hashing or sorted iteration. Supports transparent heterogeneous lookup when
 * \p KeyEqual is transparent (the default `std::equal_to<>`).
 *
 * @tparam Key Key type stored in each entry.
 * @tparam Mapped Mapped value type stored in each entry.
 * @tparam KeyEqual Equality predicate used to compare keys.
 */
template <typename Key, typename Mapped, typename KeyEqual = std::equal_to<>>
class VectorMap {
public:
  using key_type = Key;
  using mapped_type = Mapped;
  using value_type = std::pair<Key, Mapped>;
  using size_type = std::size_t;
  using iterator = value_type*;
  using const_iterator = const value_type*;

  /// Constructs an empty map.
  VectorMap() noexcept = default;

  /// Returns true when the map contains no entries.
  [[nodiscard]] bool empty() const noexcept { return storage_.empty(); }

  /// Returns the number of entries in the map.
  [[nodiscard]] size_type size() const noexcept { return storage_.size(); }

  /// Returns the currently allocated entry capacity.
  [[nodiscard]] size_type capacity() const noexcept { return storage_.capacity(); }

  /// Reserves storage for at least \p minCapacity entries.
  /// @param minCapacity Minimum number of entries to reserve.
  void reserve(size_type minCapacity) { storage_.reserve(minCapacity); }

  /// Removes all entries while retaining allocated capacity.
  void clear() noexcept { storage_.clear(); }

  /// Returns a mutable iterator to the first entry.
  iterator begin() noexcept UTILS_LIFETIME_BOUND { return storage_.begin(); }
  /// Returns a const iterator to the first entry.
  const_iterator begin() const noexcept UTILS_LIFETIME_BOUND { return storage_.begin(); }
  /// Returns a const iterator to the first entry.
  const_iterator cbegin() const noexcept UTILS_LIFETIME_BOUND { return storage_.begin(); }

  /// Returns a mutable iterator past the last entry.
  iterator end() noexcept UTILS_LIFETIME_BOUND { return storage_.end(); }
  /// Returns a const iterator past the last entry.
  const_iterator end() const noexcept UTILS_LIFETIME_BOUND { return storage_.end(); }
  /// Returns a const iterator past the last entry.
  const_iterator cend() const noexcept UTILS_LIFETIME_BOUND { return storage_.end(); }

  /// Returns a read-only span over the contiguous entry array.
  [[nodiscard]] std::span<const value_type> entries() const noexcept UTILS_LIFETIME_BOUND {
    return {storage_.begin(), storage_.size()};
  }

  /// Returns a mutable reference to the last entry. Map must be non-empty.
  value_type& back() noexcept UTILS_LIFETIME_BOUND { return storage_.back(); }
  /// Returns a const reference to the last entry. Map must be non-empty.
  const value_type& back() const noexcept UTILS_LIFETIME_BOUND { return storage_.back(); }

  /// Removes the last entry in O(1). Map must be non-empty.
  void popBack() noexcept { storage_.popBack(); }

  /**
   * Finds the entry matching \p key.
   *
   * @tparam K Key or transparent lookup key type.
   * @param key Key to search for.
   * @return Iterator to the matching entry, or \ref end() if not found.
   */
  template <typename K>
    requires requires(const KeyEqual& eq, const Key& a, const K& b) {
      { eq(a, b) } -> std::convertible_to<bool>;
    }
  iterator find(const K& key) noexcept UTILS_LIFETIME_BOUND {
    for (iterator it = begin(), finish = end(); it != finish; ++it) {
      if (keyEqual_(it->first, key)) {
        return it;
      }
    }
    return end();
  }

  /**
   * Finds the entry matching \p key.
   *
   * @tparam K Key or transparent lookup key type.
   * @param key Key to search for.
   * @return Const iterator to the matching entry, or \ref end() if not found.
   */
  template <typename K>
    requires requires(const KeyEqual& eq, const Key& a, const K& b) {
      { eq(a, b) } -> std::convertible_to<bool>;
    }
  const_iterator find(const K& key) const noexcept UTILS_LIFETIME_BOUND {
    for (const_iterator it = begin(), finish = end(); it != finish; ++it) {
      if (keyEqual_(it->first, key)) {
        return it;
      }
    }
    return end();
  }

  /**
   * Finds the mapped value for \p key, or returns `nullptr` if absent.
   *
   * @tparam K Key or transparent lookup key type.
   * @param key Key to search for.
   * @return Pointer to the mapped value, or `nullptr` if not found.
   */
  template <typename K>
    requires requires(const KeyEqual& eq, const Key& a, const K& b) {
      { eq(a, b) } -> std::convertible_to<bool>;
    }
  Mapped* findValue(const K& key) noexcept UTILS_LIFETIME_BOUND {
    const iterator it = find(key);
    return it != end() ? &it->second : nullptr;
  }

  /**
   * Finds the mapped value for \p key, or returns `nullptr` if absent.
   *
   * @tparam K Key or transparent lookup key type.
   * @param key Key to search for.
   * @return Const pointer to the mapped value, or `nullptr` if not found.
   */
  template <typename K>
    requires requires(const KeyEqual& eq, const Key& a, const K& b) {
      { eq(a, b) } -> std::convertible_to<bool>;
    }
  const Mapped* findValue(const K& key) const noexcept UTILS_LIFETIME_BOUND {
    const const_iterator it = find(key);
    return it != end() ? &it->second : nullptr;
  }

  /**
   * Returns true if \p key is present in the map.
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
   * Returns the mapped value for \p key, or \p fallback when \p key is absent.
   *
   * @tparam K Key or transparent lookup key type.
   * @param key Key to search for.
   * @param fallback Value returned when \p key is not found.
   * @return Copy of the mapped value, or \p fallback.
   */
  template <typename K>
    requires std::is_copy_constructible_v<Mapped> &&
             requires(const KeyEqual& eq, const Key& a, const K& b) {
               { eq(a, b) } -> std::convertible_to<bool>;
             }
  [[nodiscard]] Mapped valueOr(const K& key, const Mapped& fallback = Mapped{}) const {
    const const_iterator it = find(key);
    return it != end() ? it->second : fallback;
  }

  /**
   * Returns a reference to the mapped value for \p key, default-constructing one if absent.
   *
   * @param key Key to look up or insert.
   */
  Mapped& operator[](const Key& key) UTILS_LIFETIME_BOUND { return tryEmplace(key).first->second; }

  /**
   * Returns a reference to the mapped value for \p key, default-constructing one if absent.
   *
   * @param key Key to look up or move-insert.
   */
  Mapped& operator[](Key&& key) UTILS_LIFETIME_BOUND {
    return tryEmplace(std::move(key)).first->second;
  }

  /**
   * Inserts a new entry constructed from \p key and \p args if \p key is not already present.
   *
   * @tparam Args Constructor argument types for `Mapped`.
   * @param key Key to insert.
   * @param args Arguments forwarded to `Mapped`'s constructor if inserted.
   * @return Pair of iterator to the entry and `true` if inserted (`false` if already present).
   */
  template <typename... Args>
  std::pair<iterator, bool> tryEmplace(const Key& key, Args&&... args) UTILS_LIFETIME_BOUND {
    if (const iterator it = find(key); it != end()) {
      return {it, false};
    }
    value_type& inserted =
        storage_.emplaceBack(std::piecewise_construct, std::forward_as_tuple(key),
                             std::forward_as_tuple(std::forward<Args>(args)...));
    return {&inserted, true};
  }

  /**
   * Inserts a new entry constructed from \p key and \p args if \p key is not already present.
   *
   * @tparam Args Constructor argument types for `Mapped`.
   * @param key Key to move-insert.
   * @param args Arguments forwarded to `Mapped`'s constructor if inserted.
   * @return Pair of iterator to the entry and `true` if inserted (`false` if already present).
   */
  template <typename... Args>
  std::pair<iterator, bool> tryEmplace(Key&& key, Args&&... args) UTILS_LIFETIME_BOUND {
    if (const iterator it = find(key); it != end()) {
      return {it, false};
    }
    value_type& inserted =
        storage_.emplaceBack(std::piecewise_construct, std::forward_as_tuple(std::move(key)),
                             std::forward_as_tuple(std::forward<Args>(args)...));
    return {&inserted, true};
  }

  /**
   * Inserts \p value under \p key, or assigns \p value to the existing entry if \p key is present.
   *
   * @tparam M Value type assignable to and constructible into `Mapped`.
   * @param key Key to insert or update.
   * @param value Value to store.
   * @return Pair of iterator to the entry and `true` if newly inserted (`false` if assigned).
   */
  template <typename M>
  std::pair<iterator, bool> insertOrAssign(const Key& key, M&& value) UTILS_LIFETIME_BOUND {
    if (const iterator it = find(key); it != end()) {
      it->second = std::forward<M>(value);
      return {it, false};
    }
    value_type& inserted = storage_.emplaceBack(key, std::forward<M>(value));
    return {&inserted, true};
  }

  /**
   * Inserts \p value under \p key, or assigns \p value to the existing entry if \p key is present.
   *
   * @tparam M Value type assignable to and constructible into `Mapped`.
   * @param key Key to move-insert or update.
   * @param value Value to store.
   * @return Pair of iterator to the entry and `true` if newly inserted (`false` if assigned).
   */
  template <typename M>
  std::pair<iterator, bool> insertOrAssign(Key&& key, M&& value) UTILS_LIFETIME_BOUND {
    if (const iterator it = find(key); it != end()) {
      it->second = std::forward<M>(value);
      return {it, false};
    }
    value_type& inserted = storage_.emplaceBack(std::move(key), std::forward<M>(value));
    return {&inserted, true};
  }

  /**
   * Removes the entry matching \p key in O(1) by moving the back entry into its slot.
   * Does not preserve relative entry order.
   *
   * @tparam K Key or transparent lookup key type.
   * @param key Key to remove.
   * @return `true` if an entry was removed, `false` if \p key was not found.
   */
  template <typename K>
    requires requires(const KeyEqual& eq, const Key& a, const K& b) {
      { eq(a, b) } -> std::convertible_to<bool>;
    }
  bool erase(const K& key) noexcept {
    const iterator it = find(key);
    if (it == end()) {
      return false;
    }
    storage_.eraseUnsorted(it);
    return true;
  }

  /**
   * Removes the entry at \p pos in O(1) by moving the back entry into its slot.
   * Does not preserve relative entry order.
   *
   * @param pos Valid iterator into this map.
   * @return Iterator to the slot formerly occupied by \p pos (or \ref end() if \p pos was last).
   */
  iterator eraseUnsorted(iterator pos) noexcept UTILS_LIFETIME_BOUND {
    return storage_.eraseUnsorted(pos);
  }

  /**
   * Removes the entry at \p pos while preserving the relative order of remaining entries.
   *
   * @param pos Valid iterator into this map.
   * @return Iterator following the removed entry.
   */
  iterator eraseOrdered(iterator pos) noexcept UTILS_LIFETIME_BOUND {
    return storage_.eraseOrdered(pos);
  }

  /**
   * Removes the entry matching \p key while preserving the relative order of remaining entries.
   *
   * @tparam K Key or transparent lookup key type.
   * @param key Key to remove.
   * @return `true` if an entry was removed, `false` if \p key was not found.
   */
  template <typename K>
    requires requires(const KeyEqual& eq, const Key& a, const K& b) {
      { eq(a, b) } -> std::convertible_to<bool>;
    }
  bool eraseOrdered(const K& key) noexcept {
    const iterator it = find(key);
    if (it == end()) {
      return false;
    }
    storage_.eraseOrdered(it);
    return true;
  }

  /**
   * Removes all entries for which \p pred returns `true`, preserving relative order.
   *
   * @tparam Pred Predicate callable with `const value_type&` (or `value_type&`).
   * @param pred Predicate returning `true` for entries to remove.
   * @return Number of removed entries.
   */
  template <typename Pred>
  size_type eraseIf(Pred&& pred) {
    return storage_.eraseIf(std::forward<Pred>(pred));
  }

private:
  detail::TypedVectorStorage<value_type> storage_;
  [[no_unique_address]] KeyEqual keyEqual_{};
};

}  // namespace donner
