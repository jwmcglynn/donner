/// @file
/// Deterministic queue-progress identity and loss-retirement tests with no Vulkan driver.

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <cstdint>
#include <map>
#include <type_traits>

#include "donner/gpu/tests/GpuTestUtils.h"
#include "donner/gpu/vulkan/VulkanQueueProgress.h"

namespace donner::gpu::vulkan {
namespace {

using testing::Eq;
using testing::Optional;

template <typename Handle>
Handle FakeHandle(uintptr_t value) {
  if constexpr (std::is_pointer_v<Handle>) {
    return reinterpret_cast<Handle>(value);
  } else {
    return static_cast<Handle>(value);
  }
}

class FakeProgressApi {
public:
  FakeProgressApi() { active_ = this; }
  ~FakeProgressApi() { active_ = nullptr; }

  VulkanApi api() const {
    VulkanApi result;
    result.vkCreateEvent = CreateEvent;
    result.vkDestroyEvent = DestroyEvent;
    result.vkResetEvent = ResetEvent;
    result.vkGetEventStatus = GetEventStatus;
    return result;
  }

  void set(VkEvent event) { states_[event] = true; }

  int created = 0;
  int destroyed = 0;

private:
  static FakeProgressApi* active_;

  static VkResult VKAPI_CALL CreateEvent(VkDevice, const VkEventCreateInfo*,
                                         const VkAllocationCallbacks*, VkEvent* event) {
    *event = FakeHandle<VkEvent>(++active_->next_);
    active_->states_[*event] = false;
    ++active_->created;
    return VK_SUCCESS;
  }

  static void VKAPI_CALL DestroyEvent(VkDevice, VkEvent event, const VkAllocationCallbacks*) {
    active_->states_.erase(event);
    ++active_->destroyed;
  }

  static VkResult VKAPI_CALL ResetEvent(VkDevice, VkEvent event) {
    active_->states_[event] = false;
    return VK_SUCCESS;
  }

  static VkResult VKAPI_CALL GetEventStatus(VkDevice, VkEvent event) {
    return active_->states_[event] ? VK_EVENT_SET : VK_EVENT_RESET;
  }

  uintptr_t next_ = 100;
  std::map<VkEvent, bool> states_;
};

FakeProgressApi* FakeProgressApi::active_ = nullptr;

TEST(VulkanQueueProgressMarkerTest, SeparatesNormalCompletionFromLossRetirement) {
  FakeProgressApi fake;
  const VulkanApi api = fake.api();
  const VkDevice device = FakeHandle<VkDevice>(1);
  {
    VulkanQueueProgress progress(api, device);
    const VkEvent first = GetResultOrFail(progress.acquire());
    const VkEvent second = GetResultOrFail(progress.acquire());
    const VkEvent events[] = {first, second};
    progress.noteSubmitted(events, /*deviceId=*/7, /*submissionSerial=*/64);

    fake.set(first);
    const VulkanQueueProgressSnapshot running = progress.snapshot();
    EXPECT_THAT(running.lastCompleted, Optional(Eq(VulkanQueueProgressMarker{1, 7, 64, 0})));
    EXPECT_THAT(running.firstPending, Optional(Eq(VulkanQueueProgressMarker{2, 7, 64, 1})));
    EXPECT_THAT(running.pendingCount, Eq(1u));
    EXPECT_THAT(running.lossRetiredCount, Eq(0u));

    // Fence retirement returns the whole submission's events, even those already observed.
    // Only the unobserved command buffer belongs in the loss-retired count.
    progress.retire(events, VulkanQueueRetirement::DeviceLost);
    const VulkanQueueProgressSnapshot lost = progress.snapshot();
    EXPECT_THAT(lost.lastCompleted, Optional(Eq(VulkanQueueProgressMarker{1, 7, 64, 0})));
    EXPECT_THAT(lost.firstPending, Eq(std::nullopt));
    EXPECT_THAT(lost.lastLossRetired, Optional(Eq(VulkanQueueProgressMarker{2, 7, 64, 1})));
    EXPECT_THAT(lost.pendingCount, Eq(0u));
    EXPECT_THAT(lost.lossRetiredCount, Eq(1u));
  }
  EXPECT_THAT(fake.destroyed, Eq(fake.created));
}

TEST(VulkanQueueProgressMarkerTest, NormalFenceRetirementRecordsCompletion) {
  FakeProgressApi fake;
  const VulkanApi api = fake.api();
  VulkanQueueProgress progress(api, FakeHandle<VkDevice>(1));
  const VkEvent event = GetResultOrFail(progress.acquire());
  progress.noteSubmitted(std::span(&event, 1), /*deviceId=*/9, /*submissionSerial=*/3);
  progress.retire(std::span(&event, 1), VulkanQueueRetirement::Completed);

  const VulkanQueueProgressSnapshot snapshot = progress.snapshot();
  EXPECT_THAT(snapshot.lastCompleted, Optional(Eq(VulkanQueueProgressMarker{1, 9, 3, 0})));
  EXPECT_THAT(snapshot.lastLossRetired, Eq(std::nullopt));
  EXPECT_THAT(snapshot.pendingCount, Eq(0u));
  EXPECT_THAT(snapshot.lossRetiredCount, Eq(0u));
}

TEST(VulkanQueueProgressMarkerTest, LossRetirementKeepsHighestCrossDeviceQueueOrdinal) {
  FakeProgressApi fake;
  const VulkanApi api = fake.api();
  VulkanQueueProgress progress(api, FakeHandle<VkDevice>(1));
  const VkEvent first = GetResultOrFail(progress.acquire());
  const VkEvent second = GetResultOrFail(progress.acquire());
  progress.noteSubmitted(std::span(&first, 1), /*deviceId=*/11, /*submissionSerial=*/5);
  progress.noteSubmitted(std::span(&second, 1), /*deviceId=*/22, /*submissionSerial=*/3);

  progress.retire(std::span(&second, 1), VulkanQueueRetirement::DeviceLost);
  progress.retire(std::span(&first, 1), VulkanQueueRetirement::DeviceLost);

  const VulkanQueueProgressSnapshot snapshot = progress.snapshot();
  EXPECT_THAT(snapshot.lastLossRetired, Optional(Eq(VulkanQueueProgressMarker{2, 22, 3, 0})));
  EXPECT_THAT(snapshot.firstPending, Eq(std::nullopt));
  EXPECT_THAT(snapshot.pendingCount, Eq(0u));
  EXPECT_THAT(snapshot.lossRetiredCount, Eq(2u));
}

TEST(VulkanQueueProgressMarkerTest, InternalUploadUsesZeroIdentitySentinels) {
  FakeProgressApi fake;
  const VulkanApi api = fake.api();
  VulkanQueueProgress progress(api, FakeHandle<VkDevice>(1));
  const VkEvent event = GetResultOrFail(progress.acquire());

  progress.noteSubmitted(std::span(&event, 1));
  progress.retire(std::span(&event, 1), VulkanQueueRetirement::Completed);

  const VulkanQueueProgressSnapshot snapshot = progress.snapshot();
  EXPECT_THAT(snapshot.lastCompleted, Optional(Eq(VulkanQueueProgressMarker{1, 0, 0, 0})));
  EXPECT_THAT(snapshot.pendingCount, Eq(0u));
}

}  // namespace
}  // namespace donner::gpu::vulkan
