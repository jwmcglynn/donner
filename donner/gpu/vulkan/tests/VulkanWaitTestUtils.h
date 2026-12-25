#pragma once
/// @file
/// Helper for cases that order events around a Vulkan device's wait on a clock the case moves.

#include <gtest/gtest.h>

#include <functional>
#include <optional>

#include "donner/base/tests/StallGuard.h"
#include "donner/gpu/tests/GpuTestUtils.h"
#include "donner/gpu/vulkan/VulkanDevice.h"

namespace donner::gpu::vulkan {

/// Lets \p holder's paused command buffers through number \p count run, and waits until \p observer
/// has seen progress at the time \p clock shows. Move the clock since the last progress first.
/// @param holder Device whose submissions are paused.
/// @param observer Device over the same root, used by the calling thread.
/// @param clock Clock installed on the root.
/// @param count Command buffers to let run, counted from the first one submitted while paused.
inline void FinishPausedThrough(VulkanDevice& holder, VulkanDevice& observer,
                                const FakeProgressClock& clock, int count) {
  holder.releasePausedCommandBuffersForTest(static_cast<uint64_t>(count));
  EXPECT_TRUE(donner::tests::WaitUntil([&] { return observer.lastProgress() == clock.now(); }))
      << "command buffer " << count << " was released but never finished";
}

/**
 * Runs a wait on \p device while \p backlog steps, and returns what the wait returned. The steps
 * run on the calling thread, each time a step of the wait ends without its work done. A wait that
 * goes on for the hang guard after the last step fails the case and is let go by \p unblock.
 *
 * @param device Device the wait is on.
 * @param backlog Held work the wait is for.
 * @param unblock Lets all held work finish.
 * @param wait The wait.
 */
template <typename T>
T RunWaitBesideBacklog(VulkanDevice& device, SteppedBacklog& backlog,
                       const std::function<void()>& unblock, const std::function<T()>& wait) {
  std::optional<donner::tests::HangGuard> guard;
  bool letGo = false;
  device.setFenceWaitStepHookForTest([&] {
    if (letGo || backlog.next()) {
      return;
    }
    if (!guard.has_value()) {
      guard.emplace();
    }
    if (!guard->active()) {
      ADD_FAILURE() << "the wait did not return after the backlog's last step";
      letGo = true;
      unblock();
    }
  });
  T result = wait();
  device.setFenceWaitStepHookForTest({});
  return result;
}

}  // namespace donner::gpu::vulkan
