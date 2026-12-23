#pragma once
/// @file

#include <array>
#include <cstdint>
#include <iosfwd>
#include <span>

#include "donner/base/RcString.h"
#include "donner/base/Transform.h"
#include "donner/base/Vector2.h"

namespace donner::svg {

/**
 * One function of an SVG transform list, such as `rotate(30 10 10)`, matching the SVG 2
 * `SVGTransform` interface as a value type.
 *
 * Unlike a \ref Transform2d, it keeps the function type and its authored arguments, so a list can
 * be read, edited and written back without collapsing it to a matrix.
 *
 * @see https://www.w3.org/TR/SVG2/coords.html#InterfaceSVGTransform
 */
class TransformFunction {
public:
  /// The type of transform function.
  enum class Type : uint8_t {
    Matrix,     //!< `matrix(a b c d e f)`.
    Translate,  //!< `translate(x y)`.
    Scale,      //!< `scale(x y)`.
    Rotate,     //!< `rotate(angle)` or `rotate(angle cx cy)`.
    SkewX,      //!< `skewX(angle)`.
    SkewY,      //!< `skewY(angle)`.
  };

  /**
   * Create a `matrix()` function.
   *
   * @param parentFromLocal Matrix that maps local coordinates to the parent's.
   */
  static TransformFunction Matrix(const Transform2d& parentFromLocal);

  /**
   * Create a `translate()` function.
   *
   * @param offset Translation, in user units.
   */
  static TransformFunction Translate(const Vector2d& offset);

  /**
   * Create a `scale()` function.
   *
   * @param scale Scale factor for each axis.
   */
  static TransformFunction Scale(const Vector2d& scale);

  /**
   * Create a `rotate()` function.
   *
   * @param angleDegrees Rotation angle in degrees.
   * @param center Point to rotate around, by default the origin.
   */
  static TransformFunction Rotate(double angleDegrees, const Vector2d& center = Vector2d());

  /**
   * Create a `skewX()` function.
   *
   * @param angleDegrees Skew angle in degrees.
   */
  static TransformFunction SkewX(double angleDegrees);

  /**
   * Create a `skewY()` function.
   *
   * @param angleDegrees Skew angle in degrees.
   */
  static TransformFunction SkewY(double angleDegrees);

  /// Returns the type of this function.
  Type type() const { return type_; }

  /// Returns the angle of a `rotate()`, `skewX()` or `skewY()` in degrees, and 0 for other types.
  double angleDegrees() const;

  /// Returns the point a `rotate()` turns around, and the origin for other types.
  Vector2d center() const;

  /// Returns this function as a matrix that maps local coordinates to the parent's.
  Transform2d parentFromLocal() const;

  /**
   * Combine a list of functions into the one matrix it is equivalent to, like the SVG 2
   * `SVGTransformList.consolidate()` method. An empty list is the identity.
   *
   * @param functions Functions in authored order, so the last one applies to the content first.
   * @return Matrix that maps local coordinates to the parent's.
   */
  static Transform2d ConsolidatedParentFromLocal(std::span<const TransformFunction> functions);

  /**
   * Serialize a list of functions as the value of a `transform` attribute, for example
   * `translate(5 10) rotate(30 10 10)`. Arguments that match the default are left out, such as the
   * center of a rotation around the origin. An empty list is the empty string.
   *
   * @param functions Functions in authored order.
   */
  static RcString Serialize(std::span<const TransformFunction> functions);

  /**
   * Equality operator, true if the type and every argument are equal.
   *
   * @param other Function to compare with.
   */
  bool operator==(const TransformFunction& other) const = default;

  /**
   * Output the name of a function type, such as `rotate`.
   *
   * @param os Output stream.
   * @param type Function type to output.
   */
  friend std::ostream& operator<<(std::ostream& os, Type type);

  /**
   * Output the function in attribute syntax, such as `rotate(30 10 10)`.
   *
   * @param os Output stream.
   * @param function Function to output.
   */
  friend std::ostream& operator<<(std::ostream& os, const TransformFunction& function);

private:
  /**
   * Create a function from its raw arguments.
   *
   * @param type Type of the function.
   * @param arguments Arguments as stored in \ref arguments_.
   */
  TransformFunction(Type type, const std::array<double, 6>& arguments)
      : type_(type), arguments_(arguments) {}

  Type type_;  //!< Type of the function.
  /// Arguments in the order the function takes them, with defaults filled in and the rest zero.
  std::array<double, 6> arguments_;
};

}  // namespace donner::svg
