#pragma once
/// @file

#include <memory>
#include <optional>
#include <utility>

#include "donner/base/ParseDiagnostic.h"
#include "donner/base/Utils.h"

namespace donner {

/**
 * A parser result, which may contain a result of type \a T, or an error, or both.
 *
 * @tparam T Result type.
 */
template <typename T>
class ParseResult {
public:
  /**
   * Construct from a successful result.
   */
  /* implicit */ ParseResult(T&& result) : result_(std::move(result)) {}

  /**
   * Construct from a successful result.
   */
  /* implicit */ ParseResult(const T& result) : result_(result) {}

  /**
   * Construct from an error.
   */
  /* implicit */ ParseResult(ParseDiagnostic&& error)
      : error_(std::make_unique<ParseDiagnostic>(std::move(error))) {}

  /**
   * Construct from an error by value.
   */
  /* implicit */ ParseResult(const ParseDiagnostic& error)
      : error_(std::make_unique<ParseDiagnostic>(error)) {}

  /**
   * Return a result, but also an error. Used in the case where partial parse results may be
   * returned.
   */
  ParseResult(T&& result, ParseDiagnostic&& error)
      : result_(std::move(result)), error_(std::make_unique<ParseDiagnostic>(std::move(error))) {}

  /// Copy constructor.
  ParseResult(const ParseResult& other)
      : result_(other.result_),
        error_(other.error_ ? std::make_unique<ParseDiagnostic>(*other.error_) : nullptr) {}

  /// Move constructor.
  ParseResult(ParseResult&&) noexcept = default;

  /// Copy assignment operator.
  ParseResult& operator=(const ParseResult& other) {
    if (this != &other) {
      result_ = other.result_;
      error_ = other.error_ ? std::make_unique<ParseDiagnostic>(*other.error_) : nullptr;
    }
    return *this;
  }

  /// Move assignment operator.
  ParseResult& operator=(ParseResult&&) noexcept = default;

  /// Destructor.
  ~ParseResult() = default;

  /**
   * Returns the contained result.
   *
   * @pre There is a valid result, i.e. \ref hasResult() returns true.
   */
  T& result() & {
    UTILS_RELEASE_ASSERT(hasResult());
    return result_.value();
  }

  /**
   * Returns the contained result.
   *
   * @pre There is a valid result, i.e. \ref hasResult() returns true.
   */
  T&& result() && {
    UTILS_RELEASE_ASSERT(hasResult());
    return std::move(result_.value());
  }

  /**
   * Returns the contained result.
   *
   * @pre There is a valid result, i.e. \ref hasResult() returns true.
   */
  const T& result() const& {
    UTILS_RELEASE_ASSERT(hasResult());
    return result_.value();
  }

  /**
   * Returns the contained error.
   *
   * @pre There is a valid error, i.e. \ref hasError() returns true.
   */
  ParseDiagnostic& error() & {
    UTILS_RELEASE_ASSERT(hasError());
    return *error_;
  }

  /**
   * Returns the contained error.
   *
   * @pre There is a valid error, i.e. \ref hasError() returns true.
   */
  ParseDiagnostic&& error() && {
    UTILS_RELEASE_ASSERT(hasError());
    return std::move(*error_);
  }

  /**
   * Returns the contained error.
   *
   * @pre There is a valid error, i.e. \ref hasError() returns true.
   */
  const ParseDiagnostic& error() const& {
    UTILS_RELEASE_ASSERT(hasError());
    return *error_;
  }

  /// Returns true if this ParseResult contains a valid result.
  bool hasResult() const noexcept { return result_.has_value(); }

  /// Returns true if this ParseResult contains an error.
  bool hasError() const noexcept { return error_ != nullptr; }

  /**
   * Map the result of this ParseResult to a new type, by transforming the result with the provided
   * functor.
   *
   * If this ParseResult holds both a result and an error, only the mapped result is kept and the
   * error is discarded.
   *
   * @tparam Target The type to map to.
   * @tparam Functor The functor type.
   * @param functor The functor to apply to the result.
   */
  template <typename Target, typename Functor>
  ParseResult<Target> map(const Functor& functor) && {
    if (hasResult()) {
      return ParseResult<Target>(functor(std::move(result_.value())));
    } else {
      return ParseResult<Target>(std::move(*error_));
    }
  }

  /**
   * Map the error of this ParseResult to a new type, by transforming the error with the provided
   * functor.
   *
   * If this ParseResult holds both a result and an error, only the mapped error is kept and the
   * result is discarded.
   *
   * @tparam Target The type to map to.
   * @tparam Functor The functor type.
   * @param functor The functor to apply to the error.
   */
  template <typename Target, typename Functor>
  ParseResult<Target> mapError(const Functor& functor) && {
    if (hasError()) {
      return ParseResult<Target>(functor(std::move(*error_)));
    } else {
      return ParseResult<Target>(std::move(result_.value()));
    }
  }

private:
  std::optional<T> result_;
  std::unique_ptr<ParseDiagnostic> error_;
};

}  // namespace donner
