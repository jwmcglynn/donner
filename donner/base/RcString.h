#pragma once
/// @file
/// @hideincludedbygraph
// This high-fan-in foundation has no useful page-sized reverse include graph.

#include <bit>
#include <cassert>
#include <compare>
#include <cstring>
#include <format>
#include <memory>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

#include "donner/base/StringUtils.h"
#include "donner/base/Utils.h"

namespace donner {

/**
 * A reference counted string, that is copy-on-write and implements the small-string
 * optimization.
 *
 * Implements a short-string optimization similar to the libc++ `std::string` class, see
 * https://joellaity.com/2020/01/31/string.html for details.
 *
 * USAGE NOTES:
 * - This class is not thread-safe, and should not be shared between threads without
 * synchronization.
 * - \ref data() is not guaranteed to remain stable across references, and should not be stored
 * longer than the original RcString which created it.
 */
class RcString {
public:
  /*
   * The first storage byte holds the short/long tag: either the short size byte or the low byte
   * of the long size. Inspect its object representation without reading an inactive union member.
   *
   * On big-endian architectures, we would need to use the high bit instead. Since I don't have a
   * big-endian machine to test, only little-endian is currently supported.
   */
  static_assert(std::endian::native == std::endian::little, "Only little-endian is supported");

  /// Sentinel value for the maximum value of size_t, used to indicate when the size is not known.
  static constexpr size_t npos = std::string_view::npos;
  /// String iterator.
  using iterator = char*;
  /// Const string iterator.
  using const_iterator = const char*;

  /// Create an empty string.
  RcString() = default;

  /// Destructor.
  ~RcString();

  /**
   * Constructs a new RcString object by copying an existing string.
   *
   * @param data Input string to copy.
   */
  explicit RcString(std::string_view data);

  /**
   * Constructs a new RcString object from a C-style string and optional length.
   *
   * @param data C-style string.
   * @param len Length of the string, or npos to automatically measure, which requires that \p
   *   data is null-terminated.
   */
  /* implicit */ RcString(const char* data, size_t len = npos);

  /**
   * Constructs an RcString by consuming an existing vector.
   *
   * @param data Input data to consume, moved into the RcString storage.
   * @return RcString using the input data.
   */
  static RcString fromVector(std::vector<char>&& data) { return RcString(std::move(data)); }

  /**
   * Constructs an RcString using std::format-style formatting.
   *
   * @param fmt Format string (std::format syntax).
   * @param args Format arguments.
   * @return RcString containing the formatted result.
   */
  template <typename... Args>
  static RcString fromFormat(std::format_string<Args...> fmt, Args&&... args) {
    return RcString(std::format(fmt, std::forward<Args>(args)...));
  }

  /// Copy constructor.
  RcString(const RcString& other);
  /// Move constructor.
  RcString(RcString&& other) noexcept;

  /// Copy assignment operator.
  RcString& operator=(const RcString& other);

  /// Move assignment operator.
  RcString& operator=(RcString&& other) noexcept;

  /// Assignment operator from a C-style string.
  RcString& operator=(const char* data);

  /// Assignment operator from a `std::string_view`.
  RcString& operator=(std::string_view data);

  /// Cast operator to `std::string_view`. With the small-string optimization the returned view can
  /// point into this object's inline buffer, so it must not outlive the \ref RcString. Annotated
  /// `UTILS_LIFETIME_BOUND` so Clang's `-Wdangling` and clang-tidy flag binding the view to a
  /// temporary \ref RcString (the small-string-in-temporary dangle from issue #603).
  operator std::string_view() const UTILS_LIFETIME_BOUND {
    return data_.isLong() ? data_.long_.view() : data_.short_.view();
  }

  /// @name Comparison
  /// @{

  /// Spaceship equality operator to another \ref RcString.
  friend auto operator<=>(const RcString& lhs, const RcString& rhs) {
    return compareStringViews(lhs, rhs);
  }

  /// Spaceship equality operator to a C-style string.
  friend auto operator<=>(const RcString& lhs, const char* rhs) {
    return compareStringViews(lhs, rhs);
  }

  /// Spaceship equality operator to a `std::string_view`.
  friend auto operator<=>(const RcString& lhs, std::string_view rhs) {
    return compareStringViews(lhs, rhs);
  }

  //
  // Reversed comparison operators.
  //

  /// Reversed spaceship equality operator to a C-style string.
  friend auto operator<=>(const char* lhs, const RcString& rhs) {
    return compareStringViews(lhs, rhs);
  }

  /// Reversed spaceship equality operator to a `std::string_view`.
  friend auto operator<=>(std::string_view lhs, const RcString& rhs) {
    return compareStringViews(lhs, rhs);
  }

  //
  // For gtest, also implement operator== in terms of operator<=>.
  //

  /// Equality operator to another \ref RcString.
  friend bool operator==(const RcString& lhs, const RcString& rhs) {
    return (lhs <=> rhs) == std::strong_ordering::equal;
  }

  /// Equality operator to a C-style string.
  friend bool operator==(const RcString& lhs, const char* rhs) {
    return (lhs <=> rhs) == std::strong_ordering::equal;
  }

  /// Equality operator to a `std::string_view`.
  friend bool operator==(const RcString& lhs, std::string_view rhs) {
    return (lhs <=> rhs) == std::strong_ordering::equal;
  }

  /// Reversed equality operator to a C-style string.
  friend bool operator==(const char* lhs, const RcString& rhs) {
    return (lhs <=> rhs) == std::strong_ordering::equal;
  }

  /// Reversed equality operator to a `std::string_view`.
  friend bool operator==(std::string_view lhs, const RcString& rhs) {
    return (lhs <=> rhs) == std::strong_ordering::equal;
  }

  /// @}

  /// Ostream output operator.
  friend std::ostream& operator<<(std::ostream& os, const RcString& self) {
    return os << std::string_view(self);
  }

  /// @name Concatenation
  /// @{

  /// Concatenation operator with another \ref RcString.
  friend std::string operator+(const RcString& lhs, const RcString& rhs) {
    return concatStringViews(lhs, rhs);
  }

  /// Concatenation operator with a C-style string.
  friend std::string operator+(const RcString& lhs, const char* rhs) {
    return concatStringViews(lhs, rhs);
  }

  /// Concatenation operator with a `std::string_view`.
  friend std::string operator+(const RcString& lhs, std::string_view rhs) {
    return concatStringViews(lhs, rhs);
  }

  /// Reversed concatenation operator with a `std::string_view`.
  friend std::string operator+(std::string_view lhs, const RcString& rhs) {
    return concatStringViews(lhs, rhs);
  }

  /// Reversed concatenation operator with a C-style string.
  friend std::string operator+(const char* lhs, const RcString& rhs) {
    return concatStringViews(lhs, rhs);
  }

  /// @}

  /**
   * @return a pointer to the string data. With the small-string optimization the pointer can alias
   *   this object's inline buffer, so it must not outlive the \ref RcString (annotated
   *   `UTILS_LIFETIME_BOUND`). The data is not guaranteed to be null-terminated (short strings
   *   and substrings that share storage may not be), so use it together with \ref size().
   */
  const char* data() const UTILS_LIFETIME_BOUND {
    return data_.isLong() ? data_.long_.data : &data_.short_.data[0];
  }

  /**
   * @return if the string is empty.
   */
  bool empty() const { return size() == 0; }

  /**
   * @return the length of the string.
   */
  size_t size() const { return data_.isLong() ? data_.long_.size() : data_.short_.size(); }

  /**
   * @return the string as a std::string.
   */
  std::string str() const { return std::string(data(), size()); }

  // Iterators. Each aliases this object's storage (the inline buffer under the small-string
  // optimization) and must not outlive the \ref RcString (annotated `UTILS_LIFETIME_BOUND`).
  /// Begin iterator.
  const_iterator begin() const noexcept UTILS_LIFETIME_BOUND { return cbegin(); }
  /// End iterator.
  const_iterator end() const noexcept UTILS_LIFETIME_BOUND { return cend(); }
  /// Begin iterator.
  const_iterator cbegin() const noexcept UTILS_LIFETIME_BOUND { return data(); }
  /// End iterator.
  const_iterator cend() const noexcept UTILS_LIFETIME_BOUND { return data() + size(); }

  /**
   * Returns true if the string equals another all-lowercase string, with a case insensitive
   * comparison.
   *
   * Example:
   * ```
   * RcString("EXAMPLe").equalsLowercase("example"); // true
   * ```
   *
   * @param lowercaseOther string to compare to, must be lowercase.
   * @return true If the strings are equal (case insensitive).
   */
  bool equalsLowercase(std::string_view lowercaseOther) const {
    return StringUtils::EqualsLowercase(*this, lowercaseOther);
  }

  /**
   * Returns true if the string equals another string with a case-insensitive comparison.
   *
   * @param other string to compare to.
   * @return true If the strings are equal (case insensitive).
   */
  bool equalsIgnoreCase(std::string_view other) const {
    return StringUtils::Equals<StringComparison::IgnoreCase>(*this, other);
  }

  /**
   * Returns a substring of the string, returning a reference to the original string's data. Note
   * that due to the short-string optimization, this may not always reference the original data
   * and may contain a copy if the string is below the short-string threshold.
   *
   * @pre \p pos is at most \ref size().
   * @param pos The position to start the substring.
   * @param len The length of the substring, or `RcString::npos` to take the rest of the string.
   */
  RcString substr(size_t pos, size_t len = npos) const {
    return fromSlice(std::string_view(*this).substr(pos, len));
  }

  /**
   * Deduplicates the string, updating its underlying storage to ensure that it has a unique
   * reference to the underlying contents. This can be used to reduce memory usage when taking a
   * substring.
   *
   * Has no effect if the string is short due to the short-string optimization.
   */
  void dedup();

private:
  // One bit is reserved.
  static constexpr size_t kMaxSize = size_t(1) << ((sizeof(size_t) * 8) - 1);

  struct LongStringData {
    LongStringData(std::shared_ptr<std::vector<char>> storageRef, std::string_view view)
        : shiftedSize((view.size() << 1) | 1), data(view.data()), storage(std::move(storageRef)) {}

    ~LongStringData() = default;

    // Default move and copy constructors.
    LongStringData(const LongStringData&) = default;
    LongStringData& operator=(const LongStringData&) = default;
    LongStringData(LongStringData&&) = default;
    LongStringData& operator=(LongStringData&&) = default;

    size_t shiftedSize;
    const char* data;
    std::shared_ptr<std::vector<char>> storage;

    size_t size() const { return shiftedSize >> 1; }
    std::string_view view() const { return std::string_view(data, size()); }
  };

  static constexpr size_t kShortStringCapacity = sizeof(LongStringData) - 1;
  static_assert(kShortStringCapacity < 128,
                "Short string capacity must leave one bit for long string flag.");

  struct ShortStringData {
    constexpr ShortStringData() {}  // NOLINT(cppcoreguidelines-pro-type-member-init): data is not
                                    // initialized by default due to use in union

    explicit ShortStringData(std::string_view value)
        : shiftedSizeByte(static_cast<uint8_t>(value.size()) << 1) {
      std::char_traits<char>::copy(data, value.data(), value.size());
    }

    uint8_t shiftedSizeByte = 0;
    char data[kShortStringCapacity];

    size_t size() const { return shiftedSizeByte >> 1; }
    std::string_view view() const { return std::string_view(&data[0], size()); }
  };

  static_assert(std::is_trivially_copyable_v<ShortStringData>);
  static_assert(sizeof(LongStringData) == sizeof(ShortStringData),
                "Long and short string data must be the same size.");

  explicit RcString(std::shared_ptr<std::vector<char>> storage, std::string_view view)
      : data_(std::move(storage), view) {}

  /**
   * Construct an RcString from an existing vector.
   *
   * @param data Vector to move into the RcString.
   */
  explicit RcString(std::vector<char>&& data);

  RcString fromSlice(std::string_view slice) const;

  /**
   * Compares two `std::string_view`s, returning a `std::strong_ordering`.
   *
   * @param lhs Left-hand side of the comparison.
   * @param rhs Right-hand side of the comparison.
   * @return std::strong_ordering representing the comparison result.
   */
  static std::strong_ordering compareStringViews(std::string_view lhs, std::string_view rhs);

  static std::string concatStringViews(std::string_view lhs, std::string_view rhs);

  void initializeStorage(std::string_view data);

  union Storage {
    LongStringData long_;
    ShortStringData short_;

    Storage() : short_() {}
    explicit Storage(std::shared_ptr<std::vector<char>> storage, std::string_view view)
        : long_(std::move(storage), view) {}

    ~Storage();

    Storage(const Storage& other);
    Storage(Storage&& other) noexcept;
    Storage& operator=(const Storage& other);
    Storage& operator=(Storage&& other) noexcept;

    void constructShort(const ShortStringData& source) {
      std::construct_at(&short_);
      // Copy the representation without evaluating the unused, indeterminate character values.
      std::memcpy(&short_, &source, sizeof(short_));
    }

    void clear() {
      destroyActive();
      std::construct_at(&short_);
    }

    void destroyActive();

    bool isLong() const { return (*reinterpret_cast<const unsigned char*>(this) & 1) != 0; }
  };

  Storage data_;
};

}  // namespace donner

/**
 * Hash function for RcString.
 */
template <>
struct std::hash<donner::RcString> {
  /**
   * Hash function for RcString.
   *
   * @param str Input string.
   * @return std::size_t Output hash.
   */
  std::size_t operator()(const donner::RcString& str) const {
    return std::hash<std::string_view>()(str);
  }
};
