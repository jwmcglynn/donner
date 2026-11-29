#pragma once
/// @file

#include <array>
#include <cassert>
#include <cmath>
#include <cstdint>
#include <functional>
#include <iterator>
#include <limits>
#include <type_traits>
#include <utility>

#include "donner/base/Utils.h"

namespace donner {
namespace details {

/**
 * Type traits helper for converting signed types to unsigned types for \ref InRange.
 *
 * @tparam T The type to convert.
 */
template <typename T>
struct AddUnsigned {
private:
  typedef typename std::enable_if<std::is_integral<T>::value, T>::type EnableType;

public:
  typedef EnableType type;
};

template <>
struct AddUnsigned<char> {
  typedef unsigned char type;
};
template <>
struct AddUnsigned<signed char> {
  typedef unsigned char type;
};
template <>
struct AddUnsigned<short> {
  typedef unsigned short type;
};
template <>
struct AddUnsigned<int> {
  typedef unsigned int type;
};
template <>
struct AddUnsigned<long> {
  typedef unsigned long type;
};
// long long is a distinct type from long even when both are 64-bit (e.g. macOS).
// Only define this specialization when long long is not the same type as long.
template <>
struct AddUnsigned<long long> {     // NOLINT(banned_patterns: primitive template specialization)
  typedef unsigned long long type;  // NOLINT(banned_patterns: primitive template specialization)
};

// Don't define these, these don't have an unsigned counterpart.
template <>
struct AddUnsigned<bool>;
template <>
struct AddUnsigned<wchar_t>;

}  // namespace details

/**
 * Contains a set of math constants for the specified type (float or double).
 *
 * @tparam T
 */
template <typename T>
struct MathConstants {};

/// Math constants for float.
template <>
struct MathConstants<float> {
  static constexpr float kPi = 3.14159265359f;        ///< Pi.
  static constexpr float kReciprocalPi = 1.0f / kPi;  ///< 1 / Pi.
  static constexpr float kHalfPi = kPi / 2.0f;        ///< Pi / 2.
  static constexpr float kDegToRad = kPi / 180.0f;    ///< Degrees to radians ratio.
  static constexpr float kRadToDeg = 180.0f / kPi;    ///< Radians to degrees ratio.
  static constexpr float kInvSqrt2 = 0.70710678118f;  ///< 1 / sqrt(2).
};

/// Math constants for double.
template <>
struct MathConstants<double> {
  static constexpr double kPi = 3.1415926535897932384626433832795028841971693993751;  ///< Pi.
  static constexpr double kReciprocalPi = 1.0 / kPi;                                  ///< 1 / Pi.
  static constexpr double kHalfPi = kPi / 2.0;                                        ///< Pi / 2.
  static constexpr double kDegToRad = kPi / 180.0;         ///< Degrees to radians ratio.
  static constexpr double kRadToDeg = 180.0 / kPi;         ///< Radians to degrees ratio.
  static constexpr double kInvSqrt2 = 0.7071067811865475;  ///< 1 / sqrt(2).
};

/**
 * Semantically represent a narrowing conversion, such as converting a double to a float, to make
 * the conversion more visible.
 *
 * For example:
 * const float f = NarrowToFloat(1.0);
 */
inline float NarrowToFloat(double from) {
  return static_cast<float>(from);
}

/**
 * Returns minimum of the provided values.
 */
template <typename T>
inline const T& Min(const T& a, const T& b) {
  return a < b ? a : b;
}

/**
 * Returns minimum of the provided values.
 */
template <typename T, typename... Args>
inline const T& Min(const T& a, const T& b, Args&&... args) {
  return Min(Min(a, b), std::forward<Args>(args)...);
}

/**
 * Returns maximum of the provided values.
 */
template <typename T>
inline const T& Max(const T& a, const T& b) {
  return a < b ? b : a;
}

/**
 * Returns maximum of the provided values.
 */
template <typename T, typename... Args>
inline const T& Max(const T& a, const T& b, Args&&... args) {
  return Max(Max(a, b), std::forward<Args>(args)...);
}

/**
 * Returns the absolute value of the number.
 */
inline float Abs(float a) {
  return fabsf(a);
}

/**
 * Returns the absolute value of the number.
 */
inline double Abs(double a) {
  return fabs(a);
}

/**
 * Returns the absolute value of the number. For the type's lowest value, whose absolute value is
 * not representable, returns the type's maximum instead.
 */
template <typename T,
          typename = std::enable_if<std::is_integral<T>::value && std::is_signed<T>::value>>
inline T Abs(T a) {
  if (UTILS_PREDICT_FALSE(a == std::numeric_limits<T>::lowest())) {
    return std::numeric_limits<T>::max();
  }

  return a < 0 ? -a : a;
}

/**
 * Round a floating point value to the nearest integral value, rounding halfway cases toward
 * positive infinity (so -0.5 rounds to 0).
 */
template <typename T, typename = std::enable_if<std::is_floating_point<T>::value>>
inline T Round(T orig) {
  return static_cast<T>(floor(orig + 0.5));
}

/**
 * Returns linear interpolation of @a a and @a b with ratio @a t.
 *
 * @return @a a if t == 0, @a b if t == 1, and the linear interpolation else.
 */
template <typename T>
inline T Lerp(T a, T b, const float t) {
  assert(t >= 0.0f && t <= 1.0f);
  return T(a * (1.0f - t)) + (b * t);
}

/**
 * Clamps a value between low and high.
 */
template <typename T>
inline const T Clamp(T value, T low, T high) {
  return Min(Max(value, low), high);
}

/**
 * Returns if @a a equals @a b, taking possible rounding errors into account.
 *
 * The tolerance is absolute and does not scale with the magnitude of the values.
 *
 * @param a First value.
 * @param b Second value.
 * @param tolerance Maximum absolute difference considered equal, machine epsilon by default.
 */
template <typename T>
inline bool NearEquals(T a, T b, T tolerance = std::numeric_limits<T>::epsilon()) {
  return (b <= a + tolerance) && (a <= b + tolerance);
}

/**
 * Returns if @a a equals zero, taking rounding errors into account.
 *
 * @param a Value to test.
 * @param tolerance Maximum absolute value considered zero, machine epsilon by default.
 */
template <typename T>
inline bool NearZero(T a, T tolerance = std::numeric_limits<T>::epsilon()) {
  return Abs(a) <= tolerance;
}

/**
 * Test if a variable is in the inclusive range [start, end], using an optimized technique
 * that requires only one branch.  Some compilers do this automatically.
 *
 * Example:
 * \code{.cpp}
 *   if (InRange(var, 'a', 'z')) // ...
 * \endcode
 */
template <typename T, typename = std::enable_if<std::is_integral<T>::value>>
inline bool InRange(T var, T start, T end) {
  assert(start <= end);

  using UnsignedT = typename details::AddUnsigned<T>::type;
  return static_cast<UnsignedT>(var - start) <= UnsignedT(end - start);
}

/**
 * Holds the solution of a quadratic equation, as returned by \ref SolveQuadratic.
 *
 * @tparam T
 */
template <typename T>
struct QuadraticSolution {
  std::array<T, 2> solution =
      {};                    ///< Solutions to the equation, valid if \ref hasSolution is true.
  bool hasSolution = false;  ///< True if the equation has solutions.
};

/**
 * Solve a quadratic equation.
 *
 * \f$ a x^2 + b x + c = 0 \f$
 *
 * @param a First coefficient.
 * @param b Second coefficient.
 * @param c Third coefficient.
 * @return QuadraticSolution with no solution when the discriminant is negative or \p a is zero,
 *   otherwise with both roots, which are equal for a repeated root.
 */
template <typename T>
QuadraticSolution<T> SolveQuadratic(T a, T b, T c) {
  QuadraticSolution<T> res;

  // b^2 - 4ac.
  T sqrtContent = b * b - T(4) * a * c;

  // Check to see if any solutions exist.
  if (sqrtContent < T(0) || a == T(0)) {
    res.hasSolution = false;
    return res;
  }

  // Build up the equation.
  sqrtContent = sqrt(sqrtContent);

  // Solve the two conditions.
  res.solution[0] = (-b + sqrtContent) / (T(2) * a);
  res.solution[1] = (-b - sqrtContent) / (T(2) * a);
  res.hasSolution = true;
  return res;
}

namespace details {

/// Restores the max-heap invariant for a subtree rooted at \p root in `[first, first + count)`.
/// @tparam RandomIt Random-access iterator type.
/// @tparam Compare Strict weak ordering comparator.
/// @param first Start of the heap range.
/// @param root Root index to sift down.
/// @param count Number of elements in the heap.
/// @param comp Strict weak ordering comparator.
template <typename RandomIt, typename Compare>
void CompactSiftDown(RandomIt first, std::size_t root, std::size_t count, Compare& comp) {
  auto value = std::move(*(first + static_cast<std::ptrdiff_t>(root)));
  while (true) {
    std::size_t child = root * 2 + 1;
    if (child >= count) {
      break;
    }
    if (child + 1 < count && comp(*(first + static_cast<std::ptrdiff_t>(child)),
                                  *(first + static_cast<std::ptrdiff_t>(child + 1)))) {
      ++child;
    }
    if (!comp(value, *(first + static_cast<std::ptrdiff_t>(child)))) {
      break;
    }
    *(first + static_cast<std::ptrdiff_t>(root)) =
        std::move(*(first + static_cast<std::ptrdiff_t>(child)));
    root = child;
  }
  *(first + static_cast<std::ptrdiff_t>(root)) = std::move(value);
}

}  // namespace details

/**
 * In-place unstable sort with guaranteed \f$O(n \log n)\f$ worst-case time and minimal code size.
 *
 * Uses iterative heapsort instead of `std::sort` to avoid multi-kilobyte unrolled introsort
 * instantiations on cold, metadata, eviction, and UI sorting paths.
 *
 * @tparam RandomIt Random-access iterator type.
 * @tparam Compare Strict weak ordering comparator.
 * @param first Beginning of the range to sort.
 * @param last End of the range to sort.
 * @param comp Comparator returning true when its first argument precedes its second.
 */
template <typename RandomIt, typename Compare>
void CompactSort(RandomIt first, RandomIt last, Compare comp) {
  const auto diff = last - first;
  if (diff <= 1) {
    return;
  }
  const auto count = static_cast<std::size_t>(diff);
  for (std::size_t i = count / 2; i > 0; --i) {
    details::CompactSiftDown(first, i - 1, count, comp);
  }
  for (std::size_t end = count - 1; end > 0; --end) {
    std::iter_swap(first, first + static_cast<std::ptrdiff_t>(end));
    details::CompactSiftDown(first, 0, end, comp);
  }
}

/**
 * Overload of \ref CompactSort using `std::less<>`.
 *
 * @tparam RandomIt Random-access iterator type.
 * @param first Beginning of the range to sort.
 * @param last End of the range to sort.
 */
template <typename RandomIt>
void CompactSort(RandomIt first, RandomIt last) {
  CompactSort(first, last, std::less<>{});
}

}  // namespace donner
