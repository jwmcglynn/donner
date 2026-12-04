#pragma once
/// @file

#include <optional>

#include "donner/base/Box.h"
#include "donner/base/Length.h"
#include "donner/svg/components/layout/SizedElementComponent.h"
#include "donner/svg/core/PreserveAspectRatio.h"

namespace donner::svg::components {

/// Whether a root dimension can resolve without a containing-block percentage basis.
inline bool IsDefiniteRootSize(const Property<Lengthd>& property) {
  const std::optional<Lengthd> value = property.get();
  return value.has_value() && !value->usesPercentage();
}

/** Resolve the definite dimensions of an automatic root using the SVG default sizing policy. */
inline std::optional<Vector2d> ResolveDefiniteRootSize(
    const SizedElementProperties& properties, const Box2d& defaultCanvas,
    const FontMetrics& fontMetrics, std::optional<double> intrinsicAspectRatio,
    const PreserveAspectRatio& preserveAspectRatio) {
  const bool widthDefinite = IsDefiniteRootSize(properties.width);
  const bool heightDefinite = IsDefiniteRootSize(properties.height);
  const auto resolve = [&](const Property<Lengthd>& property, Lengthd::Extent extent) {
    return property.get()->toPixels(defaultCanvas, fontMetrics, extent);
  };
  if (widthDefinite && heightDefinite) {
    return Vector2d(resolve(properties.width, Lengthd::Extent::X),
                    resolve(properties.height, Lengthd::Extent::Y));
  }
  if (!widthDefinite && !heightDefinite) {
    return std::nullopt;
  }
  if (intrinsicAspectRatio && preserveAspectRatio != PreserveAspectRatio::None()) {
    if (widthDefinite) {
      const double width = resolve(properties.width, Lengthd::Extent::X);
      return Vector2d(width, width / *intrinsicAspectRatio);
    }
    const double height = resolve(properties.height, Lengthd::Extent::Y);
    return Vector2d(height * *intrinsicAspectRatio, height);
  }
  if (widthDefinite) {
    return Vector2d(resolve(properties.width, Lengthd::Extent::X), defaultCanvas.height());
  }
  return Vector2d(defaultCanvas.width(), resolve(properties.height, Lengthd::Extent::Y));
}

}  // namespace donner::svg::components
