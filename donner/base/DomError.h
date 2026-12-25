#pragma once
/// @file

#include <cstddef>
#include <cstdint>
#include <iterator>
#include <ostream>
#include <string_view>

#include "donner/base/RcString.h"

namespace donner {

/**
 * Exceptions that DOM methods throw. Donner reports them as a \ref DomError, and a scripting
 * language binding raises the exception with the name \ref DomErrorName.
 *
 * @see https://webidl.spec.whatwg.org/#idl-DOMException-error-names
 */
enum class DomErrorType : std::uint8_t {
  IndexSizeError,         ///< An index is not in the allowed range.
  HierarchyRequestError,  ///< The change would give an invalid tree.
  WrongDocumentError,     ///< The object belongs to another document.
  InvalidCharacterError,  ///< A string contains a character that is not allowed.
  NotFoundError,          ///< The object cannot be found here.
  NotSupportedError,      ///< The operation is not supported.
  InvalidStateError,      ///< The object is in a state that does not allow the operation.
  SyntaxError,            ///< A string does not match the expected syntax.
  NamespaceError,         ///< The namespace does not allow this name.
  /// Donner cannot do the operation, though the DOM has no rule against it. For example, a search
  /// reached its work limit.
  OperationError,
  TypeError,  ///< An argument has a value outside its type. Not a `DOMException`. Keep last.
};

/**
 * Returns the name of the exception, exactly as scripts see it.
 *
 * @param type Exception type.
 */
inline std::string_view DomErrorName(DomErrorType type) {
  // In the order of the enum.
  static constexpr std::string_view kNames[] = {
      "IndexSizeError", "HierarchyRequestError", "WrongDocumentError", "InvalidCharacterError",
      "NotFoundError",  "NotSupportedError",     "InvalidStateError",  "SyntaxError",
      "NamespaceError", "OperationError",        "TypeError",
  };
  static_assert(std::size(kNames) == static_cast<std::size_t>(DomErrorType::TypeError) + 1);
  return kNames[static_cast<std::size_t>(type)];
}

/**
 * Returns true if scripts see the error as a `DOMException`, or false if it is an exception of the
 * JavaScript language itself, which is `TypeError`.
 *
 * @param type Exception type.
 */
inline bool IsDomException(DomErrorType type) {
  return type != DomErrorType::TypeError;
}

/// Outputs the exception name.
inline std::ostream& operator<<(std::ostream& os, DomErrorType type) {
  return os << DomErrorName(type);
}

/// Error of a DOM method. The tree and all attributes are as they were before the call.
struct DomError {
  DomErrorType type;  ///< Which exception the DOM throws.
  RcString message;   ///< Description for developers. The wording may change.

  /// Equality operator.
  friend bool operator==(const DomError& lhs, const DomError& rhs) = default;

  /// Outputs the exception name and the message.
  friend std::ostream& operator<<(std::ostream& os, const DomError& error) {
    return os << error.type << ": " << error.message;
  }
};

}  // namespace donner
