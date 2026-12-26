#include "donner/svg/SVGPolylineElement.h"

#include <cmath>
#include <string>

#include "donner/base/FormatNumber.h"
#include "donner/svg/NumericSetterGuards.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/components/RenderingBehaviorComponent.h"
#include "donner/svg/components/shape/PolyComponent.h"
#include "donner/svg/parser/PointsListParser.h"

namespace donner::svg {
namespace {

std::string FormatPointsAttribute(const std::vector<Vector2d>& points) {
  std::string out;
  for (std::size_t i = 0; i < points.size(); ++i) {
    if (!out.empty()) {
      out.push_back(' ');
    }
    out += donner::detail::FormatNumberForSVG(points[i].x);
    out.push_back(',');
    out += donner::detail::FormatNumberForSVG(points[i].y);
  }
  return out;
}

const std::vector<Vector2d>& SnapshotPoints(const std::vector<Vector2d>* points) {
  static thread_local std::vector<Vector2d> snapshot;
  if (points) {
    snapshot = *points;
  } else {
    snapshot.clear();
  }
  return snapshot;
}

}  // namespace

SVGPolylineElement SVGPolylineElement::CreateOn(EntityHandle handle) {
  CreateEntityOn(handle, Tag, Type);
  handle.emplace<components::RenderingBehaviorComponent>(
      components::RenderingBehavior::NoTraverseChildren);
  return SVGPolylineElement(handle);
}

void SVGPolylineElement::setPoints(std::vector<Vector2d> points) {
  if (points.size() > parser::PointsListParser::kMaximumPoints ||
      !details::AllFinitePoints(points)) {
    return;
  }
  (void)setAttribute("points", FormatPointsAttribute(points));
}

const std::vector<Vector2d>& SVGPolylineElement::points() const {
  const auto* component = handle_.try_get<components::PolyComponent>();
  return SnapshotPoints(component && component->type == components::PolyComponent::Type::Polyline
                            ? &component->points
                            : nullptr);
}

std::vector<Vector2d> SVGPolylineElement::computedPoints() const {
  [[maybe_unused]] DocumentWriteAccess access = handle_.writeAccess();
  restoreStandaloneState();
  const auto* component = handle_.try_get<components::PolyComponent>();
  if (!component || component->type != components::PolyComponent::Type::Polyline) {
    return {};
  }
  const auto* animated = handle_.try_get<components::AnimatedPolyComponent>();
  return animated ? animated->points : component->points;
}

void SVGPolylineElement::invalidate() const {
  SVGGeometryElement::invalidate();
}

}  // namespace donner::svg
