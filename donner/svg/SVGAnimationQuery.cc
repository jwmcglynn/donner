#include "donner/svg/SVGAnimationQuery.h"

#include <optional>

#include "donner/svg/SVGElement.h"
#include "donner/svg/components/animation/AnimateValueComponent.h"
#include "donner/svg/components/animation/AnimationSystem.h"
#include "donner/svg/components/animation/AnimationTimeline.h"
#include "donner/svg/components/animation/SetAnimationComponent.h"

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

namespace {

void AppendIfPresent(std::vector<std::string>& values, const std::optional<std::string>& value) {
  if (value.has_value()) {
    values.push_back(*value);
  }
}

}  // namespace

std::optional<SVGAnimatedAttributeValues> AnimatedAttributeValues(const SVGElement& element) {
  return element.withReadAccess(
      [](DocumentReadAccess&, EntityHandle handle) -> std::optional<SVGAnimatedAttributeValues> {
        if (!handle) {
          return std::nullopt;
        }
        if (const auto* animate = handle.try_get<components::AnimateValueComponent>()) {
          SVGAnimatedAttributeValues result{.attributeName = animate->attributeName};
          AppendIfPresent(result.values, animate->from);
          AppendIfPresent(result.values, animate->to);
          AppendIfPresent(result.values, animate->by);
          result.values.insert(result.values.end(), animate->values.begin(), animate->values.end());
          return result;
        }
        if (const auto* set = handle.try_get<components::SetAnimationComponent>()) {
          SVGAnimatedAttributeValues result{.attributeName = set->attributeName};
          AppendIfPresent(result.values, set->to);
          return result;
        }
        return std::nullopt;
      });
}

}  // namespace donner::svg
