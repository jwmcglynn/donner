#include "donner/svg/internal/AnimationSchedule.h"

#include "donner/svg/components/animation/AnimationSystem.h"

namespace donner::svg::internal {

std::optional<double> NextAnimationFrameTime(Registry& registry) {
  return components::AnimationSystem().nextAnimationFrameTime(registry, /*loadInlineImages=*/false);
}

}  // namespace donner::svg::internal
