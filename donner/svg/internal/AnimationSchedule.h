#pragma once
/// @file
/// Internal bridge exposing `components::AnimationSystem::nextAnimationFrameTime` to the editor.

#include <optional>
#include <utility>

#include "donner/base/EcsRegistry.h"

namespace donner::svg::internal {

/**
 * Return the earliest document time, in seconds, at which the document's animated appearance
 * will next change, or `std::nullopt` when static, finished, or in `SecureStatic` mode.
 *
 * Inspects already-loaded image resources without decoding inline or external `<image>` URLs on
 * the caller's thread.
 *
 * @param registry Document storage (caller must hold write access).
 * @return Next change time in seconds, or `std::nullopt` if nothing changes in the future.
 */
std::optional<double> NextAnimationFrameTime(Registry& registry);

/// Preview transport extent and common-loop flag; caller holds document write access.
std::pair<double, bool> PreviewRange(Registry& registry);

}  // namespace donner::svg::internal
