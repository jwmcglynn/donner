#include "donner/svg/SVGPathElement.h"

#include <algorithm>
#include <cmath>

#include "donner/base/FormatNumber.h"
#include "donner/svg/NumericSetterGuards.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/components/RenderingBehaviorComponent.h"
#include "donner/svg/components/shape/PathComponent.h"
#include "donner/svg/parser/PathParser.h"

namespace donner::svg {

SVGPathElement SVGPathElement::CreateOn(EntityHandle handle) {
  CreateEntityOn(handle, Tag, Type);
  handle.emplace<components::RenderingBehaviorComponent>(
      components::RenderingBehavior::NoTraverseChildren);
  handle.emplace<components::PathComponent>();
  return SVGPathElement(handle);
}

RcString SVGPathElement::d() const {
  if (const auto* path = handle_.try_get<components::PathComponent>()) {
    if (auto maybeD = path->d.get()) {
      return maybeD.value();
    }
  }

  return "";
}

void SVGPathElement::setD(RcString d) {
  auto mutation = mutationScope([this]() { invalidate(); });
  handle_.get_or_emplace<components::PathComponent>(mutation.access()).splineOverride.reset();
  (void)setAttribute("d", d);
}

void SVGPathElement::setSpline(const Path& spline) {
  if (spline.commands().size() > parser::PathParser::kMaximumCommands ||
      spline.points().size() > parser::PathParser::kMaximumPoints ||
      !details::AllFinitePoints(spline.points())) {
    return;
  }
  auto mutation = mutationScope([this]() { invalidate(); });
  handle_.get_or_emplace<components::PathComponent>(mutation.access()).splineOverride.reset();
  (void)setAttribute("d", spline.toSVGPathData());
}

Expected<std::optional<std::size_t>, DomError> SVGPathElement::getPathSegmentAtLength(
    double distance) const {
  if (!std::isfinite(distance)) {
    return Unexpected(DomError{DomErrorType::TypeError, "Distance is not finite"});
  }
  const std::optional<Path> spline = computedSpline();
  if (!spline || spline->empty()) {
    return std::optional<std::size_t>();
  }
  const std::optional<std::size_t> index = spline->commandIndexAtArcLength(distance);
  if (!index) {
    return Unexpected(DomError{DomErrorType::InvalidStateError, "Path cannot be measured"});
  }
  return index;
}

}  // namespace donner::svg
