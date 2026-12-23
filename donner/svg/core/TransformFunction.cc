#include "donner/svg/core/TransformFunction.h"

#include <cstddef>
#include <ostream>
#include <string>
#include <string_view>

#include "donner/base/FormatNumber.h"
#include "donner/base/MathUtils.h"
#include "donner/base/Utils.h"

namespace donner::svg {

namespace {

std::string_view FunctionName(TransformFunction::Type type) {
  switch (type) {
    case TransformFunction::Type::Matrix: return "matrix";
    case TransformFunction::Type::Translate: return "translate";
    case TransformFunction::Type::Scale: return "scale";
    case TransformFunction::Type::Rotate: return "rotate";
    case TransformFunction::Type::SkewX: return "skewX";
    case TransformFunction::Type::SkewY: return "skewY";
  }

  UTILS_UNREACHABLE();
}

/// Number of leading arguments to write, leaving out trailing ones that match their default.
std::size_t SerializedArgumentCount(TransformFunction::Type type,
                                    const std::array<double, 6>& arguments) {
  switch (type) {
    case TransformFunction::Type::Matrix: return 6;
    case TransformFunction::Type::Translate: return arguments[1] == 0.0 ? 1 : 2;
    case TransformFunction::Type::Scale: return arguments[1] == arguments[0] ? 1 : 2;
    case TransformFunction::Type::Rotate: return arguments[1] == 0.0 && arguments[2] == 0.0 ? 1 : 3;
    case TransformFunction::Type::SkewX: [[fallthrough]];
    case TransformFunction::Type::SkewY: return 1;
  }

  UTILS_UNREACHABLE();
}

void AppendFunction(std::string& output, TransformFunction::Type type,
                    const std::array<double, 6>& arguments) {
  output += FunctionName(type);
  output += '(';
  const std::size_t count = SerializedArgumentCount(type, arguments);
  for (std::size_t i = 0; i < count; ++i) {
    if (i != 0) {
      output += ' ';
    }
    output += donner::detail::FormatNumberForSVG(arguments[i]);
  }
  output += ')';
}

}  // namespace

TransformFunction TransformFunction::Matrix(const Transform2d& parentFromLocal) {
  const double (&values)[6] = parentFromLocal.data;
  return TransformFunction(Type::Matrix,
                           {values[0], values[1], values[2], values[3], values[4], values[5]});
}

TransformFunction TransformFunction::Translate(const Vector2d& offset) {
  return TransformFunction(Type::Translate, {offset.x, offset.y});
}

TransformFunction TransformFunction::Scale(const Vector2d& scale) {
  return TransformFunction(Type::Scale, {scale.x, scale.y});
}

TransformFunction TransformFunction::Rotate(double angleDegrees, const Vector2d& center) {
  return TransformFunction(Type::Rotate, {angleDegrees, center.x, center.y});
}

TransformFunction TransformFunction::SkewX(double angleDegrees) {
  return TransformFunction(Type::SkewX, {angleDegrees});
}

TransformFunction TransformFunction::SkewY(double angleDegrees) {
  return TransformFunction(Type::SkewY, {angleDegrees});
}

double TransformFunction::angleDegrees() const {
  const bool hasAngle = type_ == Type::Rotate || type_ == Type::SkewX || type_ == Type::SkewY;
  return hasAngle ? arguments_[0] : 0.0;
}

Vector2d TransformFunction::center() const {
  return type_ == Type::Rotate ? Vector2d(arguments_[1], arguments_[2]) : Vector2d();
}

Transform2d TransformFunction::parentFromLocal() const {
  switch (type_) {
    case Type::Matrix: {
      Transform2d parentFromLocal(Transform2d::uninitialized);
      for (std::size_t i = 0; i < arguments_.size(); ++i) {
        parentFromLocal.data[i] = arguments_[i];
      }
      return parentFromLocal;
    }
    case Type::Translate: return Transform2d::Translate(Vector2d(arguments_[0], arguments_[1]));
    case Type::Scale: return Transform2d::Scale(Vector2d(arguments_[0], arguments_[1]));
    case Type::Rotate: {
      const double radians = arguments_[0] * MathConstants<double>::kDegToRad;
      const Vector2d offset = center();
      // `Vector2d` compares with a tolerance, which would drop a tiny center.
      if (offset.x == 0.0 && offset.y == 0.0) {
        return Transform2d::Rotate(radians);
      }
      const Transform2d centeredFromLocal = Transform2d::Translate(-offset);
      const Transform2d rotatedFromCentered = Transform2d::Rotate(radians);
      const Transform2d parentFromRotated = Transform2d::Translate(offset);
      return centeredFromLocal * rotatedFromCentered * parentFromRotated;
    }
    case Type::SkewX: return Transform2d::SkewX(arguments_[0] * MathConstants<double>::kDegToRad);
    case Type::SkewY: return Transform2d::SkewY(arguments_[0] * MathConstants<double>::kDegToRad);
  }

  UTILS_UNREACHABLE();
}

Transform2d TransformFunction::ConsolidatedParentFromLocal(
    std::span<const TransformFunction> functions) {
  Transform2d parentFromLocal;
  for (const TransformFunction& function : functions) {
    // Each function applies before the ones to its left.
    const Transform2d localFromInner = function.parentFromLocal();
    parentFromLocal = localFromInner * parentFromLocal;
  }
  return parentFromLocal;
}

RcString TransformFunction::Serialize(std::span<const TransformFunction> functions) {
  std::string output;
  for (const TransformFunction& function : functions) {
    if (!output.empty()) {
      output += ' ';
    }
    AppendFunction(output, function.type_, function.arguments_);
  }
  return RcString(output);
}

std::ostream& operator<<(std::ostream& os, TransformFunction::Type type) {
  return os << FunctionName(type);
}

std::ostream& operator<<(std::ostream& os, const TransformFunction& function) {
  std::string output;
  AppendFunction(output, function.type_, function.arguments_);
  return os << output;
}

}  // namespace donner::svg
