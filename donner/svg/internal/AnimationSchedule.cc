#include "donner/svg/internal/AnimationSchedule.h"

#include "donner/svg/components/animation/AnimationSystem.h"

namespace donner::svg::internal {

std::optional<double> NextAnimationFrameTime(Registry& registry) {
  return components::AnimationSystem().nextAnimationFrameTime(registry, /*loadInlineImages=*/false);
}

std::pair<double, bool> PreviewRange(Registry& registry) {
  return components::AnimationSystem::previewRange(registry);
}

}  // namespace donner::svg::internal
