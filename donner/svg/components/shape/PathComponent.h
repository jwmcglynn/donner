#pragma once
/// @file

#include "donner/base/Path.h"
#include "donner/base/RcString.h"
#include "donner/svg/properties/Property.h"

namespace donner::svg::components {

/**
 * Parameters for a \ref xml_path element.
 */
struct PathComponent {
  /// The path data string, defaults to an empty string.
  Property<RcString> d{"d", []() -> std::optional<RcString> { return RcString(); }};

  /// Overridden path spline, if the user has provided a pre-parsed spline through \ref
  /// SVGPathElement::setSpline. If set, \ref d will not be used.
  std::optional<Path> splineOverride;

  /// Get all properties as a tuple.
  auto allProperties() { return std::forward_as_tuple(d); }
};

/**
 * Active animation override for a \ref xml_path element's path data string.
 *
 * Stored separately from \ref PathComponent so `d()` and `splineOverride` retain the authored base
 * path while rendering and `computedSpline()` read the presented path data.
 */
struct AnimatedPathComponent {
  /// Animated path data string presented at the last render preparation.
  RcString d;
};

}  // namespace donner::svg::components
