#pragma once
/// @file

#include <memory>
#include <optional>
#include <ostream>
#include <type_traits>
#include <utility>

#include "donner/base/Utils.h"

namespace donner {

/**
 * Wraps an error so that it converts to an \ref Expected in the error state, like
 * `std::unexpected`.
 *
 * ```
 * return Unexpected(DomError{DomErrorType::IndexSizeError, "Index out of range"});
 * ```
 *
 * @tparam E Error type.
 */
template <typename E>
class Unexpected {
public:
  /**
   * Wrap an error.
   *
   * @param error Error to wrap.
   */
  explicit Unexpected(E error) : error_(std::move(error)) {}

  /// Returns the error.
  const E& error() const& UTILS_LIFETIME_BOUND { return error_; }

  /// Moves the error out.
  E&& error() && UTILS_LIFETIME_BOUND { return std::move(error_); }

private:
  E error_;
};

namespace details {

/// True if \a T is a `std::optional`. At namespace scope because GCC rejects a partial
/// specialization of a variable template inside a class.
template <typename T>
inline constexpr bool kIsOptional = false;

/// Specialization for `std::optional`.
template <typename T>
inline constexpr bool kIsOptional<std::optional<T>> = true;

}  // namespace details

/**
 * Holds either a value of type \a T or an error of type \a E, never both and never neither. It is
 * modelled on `std::expected` from C++23, which Donner cannot use since it is built as C++20.
 *
 * ```
 * if (Expected<Vector2d, DomError> start = text.getStartPositionOfChar(0)) {
 *   use(*start);
 * } else {
 *   report(start.error());
 * }
 * ```
 *
 * It has two deliberate differences from `std::expected`:
 *
 * - Reading the value of an error, or the error of a value, stops the program in every build. In
 *   the standard, `*`, `->` and `error()` are undefined behavior then.
 * - There is no conversion to `bool` when \a T is `bool` or `std::optional`. `if (result)` would
 *   ask whether the call succeeded, but reads as if it asked for the answer. Use \ref has_value.
 *
 * @tparam T Value type, or `void` when success carries no value.
 * @tparam E Error type.
 */
template <typename T, typename E>
class Expected {
  static_assert(std::is_object_v<T> && !std::is_const_v<T>);
  static_assert(std::is_object_v<E> && !std::is_const_v<E>);

public:
  /// Type of the value.
  using value_type = T;
  /// Type of the error.
  using error_type = E;

  /**
   * Construct from a value.
   *
   * @param value Value to copy.
   */
  /* implicit */ Expected(const T& value) : value_(value), hasValue_(true) {}

  /**
   * Construct from a value.
   *
   * @param value Value to move from.
   */
  /* implicit */ Expected(T&& value) : value_(std::move(value)), hasValue_(true) {}

  /**
   * Construct from an error.
   *
   * @param error Wrapped error.
   */
  /* implicit */ Expected(Unexpected<E> error)
      : error_(std::move(error).error()), hasValue_(false) {}

  /// Copy constructor.
  Expected(const Expected& other)
    requires(std::is_copy_constructible_v<T> && std::is_copy_constructible_v<E>)
      : hasValue_(other.hasValue_) {
    if (hasValue_) {
      std::construct_at(std::addressof(value_), other.value_);
    } else {
      std::construct_at(std::addressof(error_), other.error_);
    }
  }

  /// Move constructor. \p other keeps its state, with a moved-from value or error.
  Expected(Expected&& other) noexcept : hasValue_(other.hasValue_) {
    moveConstructFrom(std::move(other));
  }

  /// Destructor.
  ~Expected() { destroy(); }

  /// Copy and move assignment operator.
  Expected& operator=(Expected other) noexcept {
    destroy();
    hasValue_ = other.hasValue_;
    moveConstructFrom(std::move(other));
    return *this;
  }

  /// Returns true if this holds a value, or false if it holds an error.
  bool has_value() const { return hasValue_; }

  /// Returns true if this holds a value. Not available when \a T is `bool` or `std::optional`.
  explicit operator bool() const
    requires(!std::is_same_v<T, bool> && !details::kIsOptional<T>)
  {
    return hasValue_;
  }

  /**
   * Returns the value.
   *
   * @pre \ref has_value returns true.
   */
  T& value() & UTILS_LIFETIME_BOUND {
    UTILS_RELEASE_ASSERT(hasValue_);
    return value_;
  }

  /// @copydoc value()
  const T& value() const& UTILS_LIFETIME_BOUND {
    UTILS_RELEASE_ASSERT(hasValue_);
    return value_;
  }

  /// @copydoc value()
  T&& value() && UTILS_LIFETIME_BOUND {
    UTILS_RELEASE_ASSERT(hasValue_);
    return std::move(value_);
  }

  /// @copydoc value()
  T& operator*() & UTILS_LIFETIME_BOUND { return value(); }

  /// @copydoc value()
  const T& operator*() const& UTILS_LIFETIME_BOUND { return value(); }

  /// @copydoc value()
  T&& operator*() && UTILS_LIFETIME_BOUND { return std::move(*this).value(); }

  /// @copydoc value()
  T* operator->() UTILS_LIFETIME_BOUND { return std::addressof(value()); }

  /// @copydoc value()
  const T* operator->() const UTILS_LIFETIME_BOUND { return std::addressof(value()); }

  /**
   * Returns the value, or \p fallback if this holds an error.
   *
   * @param fallback Result to use for an error.
   */
  template <typename U>
  T value_or(U&& fallback) const& {
    return hasValue_ ? value_ : static_cast<T>(std::forward<U>(fallback));
  }

  /// @copydoc value_or()
  template <typename U>
  T value_or(U&& fallback) && {
    return hasValue_ ? std::move(value_) : static_cast<T>(std::forward<U>(fallback));
  }

  /**
   * Returns the error.
   *
   * @pre \ref has_value returns false.
   */
  const E& error() const& UTILS_LIFETIME_BOUND {
    UTILS_RELEASE_ASSERT(!hasValue_);
    return error_;
  }

  /// @copydoc error()
  E&& error() && UTILS_LIFETIME_BOUND {
    UTILS_RELEASE_ASSERT(!hasValue_);
    return std::move(error_);
  }

  /// Returns true if both hold equal values or both hold equal errors.
  friend bool operator==(const Expected& lhs, const Expected& rhs) {
    if (lhs.hasValue_ != rhs.hasValue_) {
      return false;
    }
    return lhs.hasValue_ ? lhs.value_ == rhs.value_ : lhs.error_ == rhs.error_;
  }

  /// Outputs the value or the error, if both types have an output operator. Not available for
  /// `std::optional`, which has none in the standard library.
  friend std::ostream& operator<<(std::ostream& os, const Expected& self)
    requires(!details::kIsOptional<T> &&
             requires(const T& value, const E& error) { os << value << error; })
  {
    if (self.hasValue_) {
      return os << self.value_;
    }
    return os << "error: " << self.error_;
  }

private:
  void moveConstructFrom(Expected&& other) noexcept {
    static_assert(std::is_nothrow_move_constructible_v<T> &&
                  std::is_nothrow_move_constructible_v<E>);
    if (hasValue_) {
      std::construct_at(std::addressof(value_), std::move(other.value_));
    } else {
      std::construct_at(std::addressof(error_), std::move(other.error_));
    }
  }

  void destroy() {
    if (hasValue_) {
      std::destroy_at(std::addressof(value_));
    } else {
      std::destroy_at(std::addressof(error_));
    }
  }

  // A union is about a third smaller in code than `std::variant` here, and has no third state.
  union {
    T value_;
    E error_;
  };
  bool hasValue_;
};

/**
 * Success without a value, or an error of type \a E. A default-constructed object is a success:
 *
 * ```
 * Expected<void, DomError> check() { return {}; }
 * ```
 *
 * @tparam E Error type.
 */
template <typename E>
class Expected<void, E> {
public:
  /// Type of the value.
  using value_type = void;
  /// Type of the error.
  using error_type = E;

  /// Construct a success.
  Expected() = default;

  /**
   * Construct from an error.
   *
   * @param error Wrapped error.
   */
  /* implicit */ Expected(Unexpected<E> error) : error_(std::move(error).error()) {}

  /// Returns true for a success, or false if this holds an error.
  bool has_value() const { return !error_.has_value(); }

  /// Returns true for a success.
  explicit operator bool() const { return has_value(); }

  /**
   * Checks that this is a success.
   *
   * @pre \ref has_value returns true.
   */
  void value() const { UTILS_RELEASE_ASSERT(has_value()); }

  /**
   * Returns the error.
   *
   * @pre \ref has_value returns false.
   */
  const E& error() const& UTILS_LIFETIME_BOUND {
    UTILS_RELEASE_ASSERT(!has_value());
    return *error_;
  }

  /// @copydoc error()
  E&& error() && UTILS_LIFETIME_BOUND {
    UTILS_RELEASE_ASSERT(!has_value());
    return std::move(*error_);
  }

  /// Returns true if both are a success or both hold equal errors.
  friend bool operator==(const Expected& lhs, const Expected& rhs) {
    return lhs.error_ == rhs.error_;
  }

  /// Outputs "success" or the error.
  friend std::ostream& operator<<(std::ostream& os, const Expected& self)
    requires requires(std::ostream& out, const E& error) { out << error; }
  {
    if (self.has_value()) {
      return os << "success";
    }
    return os << "error: " << *self.error_;
  }

private:
  std::optional<E> error_;
};

}  // namespace donner
