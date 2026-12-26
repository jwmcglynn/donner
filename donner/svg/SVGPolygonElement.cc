#include "donner/svg/SVGPolygonElement.h"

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

SVGPolygonElement SVGPolygonElement::CreateOn(EntityHandle handle) {
  CreateEntityOn(handle, Tag, Type);
  handle.emplace<components::RenderingBehaviorComponent>(
      components::RenderingBehavior::NoTraverseChildren);
  return SVGPolygonElement(handle);
}

void SVGPolygonElement::setPoints(std::vector<Vector2d> points) {
  if (points.size() > parser::PointsListParser::kMaximumPoints ||
      !details::AllFinitePoints(points)) {
    return;
  }
  (void)setAttribute("points", FormatPointsAttribute(points));
}

const std::vector<Vector2d>& SVGPolygonElement::points() const {
  const auto* component = handle_.try_get<components::PolyComponent>();
  return SnapshotPoints(component && component->type == components::PolyComponent::Type::Polygon
                            ? &component->points
                            : nullptr);
}

std::vector<Vector2d> SVGPolygonElement::computedPoints() const {
  [[maybe_unused]] DocumentWriteAccess access = handle_.writeAccess();
  restoreStandaloneState();
  const auto* component = handle_.try_get<components::PolyComponent>();
  if (!component || component->type != components::PolyComponent::Type::Polygon) {
    return {};
  }
  const auto* animated = handle_.try_get<components::AnimatedPolyComponent>();
  return animated ? animated->points : component->points;
}

void SVGPolygonElement::invalidate() const {
  SVGGeometryElement::invalidate();
}

}  // namespace donner::svg
