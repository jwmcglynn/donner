#include "donner/svg/SVGAnimationQuery.h"

#include <optional>

#include "donner/svg/SVGElement.h"
#include "donner/svg/components/animation/AnimationSystem.h"
#include "donner/svg/components/animation/AnimationTimeline.h"

namespace donner::svg {

bool IsAnimationTarget(const SVGElement& element) {
  return element.withReadAccess([](DocumentReadAccess&, EntityHandle handle) {
    return handle &&
           components::AnimationSystem().isAnimationTarget(*handle.registry(), handle.entity());
  });
}

std::vector<std::string> AnimationTimingSourceIds(std::string_view timeList) {
  std::vector<std::string> ids;
  const std::optional<std::vector<components::AnimationTimeSpecifier>> specifiers =
      components::ParseAnimationTimeList(timeList);
  if (!specifiers.has_value()) {
    return ids;
  }
  for (const components::AnimationTimeSpecifier& specifier : *specifiers) {
    if (!specifier.sourceId.empty()) {
      ids.push_back(specifier.sourceId);
    }
  }
  return ids;
}

}  // namespace donner::svg
