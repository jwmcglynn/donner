/// @file
/// Regression tests for staged texture upload queue-progress tracking and teardown fence waits,
/// exercised through a fake Vulkan entry-point table so they run deterministically on every
/// platform without a Vulkan driver.

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <map>
#include <memory>
#include <optional>
#include <thread>
#include <type_traits>
#include <vector>

#include "donner/gpu/GpuLimits.h"
#include "donner/gpu/tests/GpuTestUtils.h"
#include "donner/gpu/vulkan/VulkanDevice.h"
#include "donner/gpu/vulkan/VulkanLoader.h"

namespace donner::gpu::vulkan {
namespace {

using testing::Eq;
using testing::IsNull;
using testing::NotNull;

template <typename Handle>
Handle FakeHandle(uintptr_t value) {
  if constexpr (std::is_pointer_v<Handle>) {
    return reinterpret_cast<Handle>(value);
  } else {
    return static_cast<Handle>(value);
  }
}

/// Fake Vulkan entry-point table that simulates staged texture uploads, per-command-buffer
/// `vkCmdSetEvent` signaling on fence completion, and configurable per-fence completion delays.
class FakeUploadVulkanHarness {
public:
  struct FencePlan {
    /// Time this fence must be waited on before signalling, or negative to stall forever.
    std::chrono::milliseconds delay{0};
    /// Wall-clock time when waiting on this fence began.
    std::optional<std::chrono::steady_clock::time_point> waitStartedAt;
    /// Whether this fence has signalled.
    bool signalled = false;
    /// Events recorded in the command buffers submitted with this fence.
    std::vector<VkEvent> events;
  };

  FakeUploadVulkanHarness() { active_ = this; }
  ~FakeUploadVulkanHarness() { active_ = nullptr; }

  VulkanApi makeApi() const {
    VulkanApi api;
    api.vkDestroyInstance = DestroyInstance;
    api.vkDestroyDevice = DestroyDevice;
    api.vkDestroyCommandPool = DestroyCommandPool;
    api.vkCreateImage = CreateImage;
    api.vkDestroyImage = DestroyImage;
    api.vkGetImageMemoryRequirements = GetImageMemoryRequirements;
    api.vkBindImageMemory = BindImageMemory;
    api.vkCreateBuffer = CreateBuffer;
    api.vkDestroyBuffer = DestroyBuffer;
    api.vkGetBufferMemoryRequirements = GetBufferMemoryRequirements;
    api.vkAllocateMemory = AllocateMemory;
    api.vkFreeMemory = FreeMemory;
    api.vkBindBufferMemory = BindBufferMemory;
    api.vkMapMemory = MapMemory;
    api.vkAllocateCommandBuffers = AllocateCommandBuffers;
    api.vkFreeCommandBuffers = FreeCommandBuffers;
    api.vkBeginCommandBuffer = BeginCommandBuffer;
    api.vkEndCommandBuffer = EndCommandBuffer;
    api.vkCmdPipelineBarrier = CmdPipelineBarrier;
    api.vkCmdCopyBufferToImage = CmdCopyBufferToImage;
    api.vkCmdSetEvent = CmdSetEvent;
    api.vkCreateFence = CreateFence;
    api.vkDestroyFence = DestroyFence;
    api.vkWaitForFences = WaitForFences;
    api.vkGetFenceStatus = GetFenceStatus;
    api.vkCreateEvent = CreateEvent;
    api.vkDestroyEvent = DestroyEvent;
    api.vkResetEvent = ResetEvent;
    api.vkGetEventStatus = GetEventStatus;
    api.vkQueueSubmit = QueueSubmit;
    api.vkDeviceWaitIdle = DeviceWaitIdle;
    return api;
  }

  std::vector<std::chrono::milliseconds> fenceDelays;
  size_t nextFenceDelayIndex = 0;

  uintptr_t nextHandle = 100;
  std::map<VkCommandBuffer, std::vector<VkEvent>> recordedEvents;
  std::map<VkFence, FencePlan> fences;
  std::map<VkEvent, bool> eventSet;
  std::vector<std::vector<uint8_t>> mappedAllocations;

  int eventsCreated = 0;
  int eventsDestroyed = 0;
  int eventsReset = 0;
  int cmdSetEventCalls = 0;
  int fencesDestroyed = 0;
  bool deviceDestroyed = false;
  bool instanceDestroyed = false;
  bool eventsDestroyedBeforeDevice = true;

private:
  static FakeUploadVulkanHarness* active_;

  static void VKAPI_CALL DestroyInstance(VkInstance, const VkAllocationCallbacks*) {
    active_->instanceDestroyed = true;
  }

  static void VKAPI_CALL DestroyDevice(VkDevice, const VkAllocationCallbacks*) {
    if (active_->eventsDestroyed != active_->eventsCreated) {
      active_->eventsDestroyedBeforeDevice = false;
    }
    active_->deviceDestroyed = true;
  }

  static void VKAPI_CALL DestroyCommandPool(VkDevice, VkCommandPool, const VkAllocationCallbacks*) {
  }

  static VkResult VKAPI_CALL CreateImage(VkDevice, const VkImageCreateInfo*,
                                         const VkAllocationCallbacks*, VkImage* image) {
    *image = FakeHandle<VkImage>(active_->nextHandle++);
    return VK_SUCCESS;
  }

  static void VKAPI_CALL DestroyImage(VkDevice, VkImage, const VkAllocationCallbacks*) {}

  static void VKAPI_CALL GetImageMemoryRequirements(VkDevice, VkImage,
                                                    VkMemoryRequirements* requirements) {
    requirements->size = 1024;
    requirements->alignment = 16;
    requirements->memoryTypeBits = 1;
  }

  static VkResult VKAPI_CALL BindImageMemory(VkDevice, VkImage, VkDeviceMemory, VkDeviceSize) {
    return VK_SUCCESS;
  }

  static VkResult VKAPI_CALL CreateBuffer(VkDevice, const VkBufferCreateInfo*,
                                          const VkAllocationCallbacks*, VkBuffer* buffer) {
    *buffer = FakeHandle<VkBuffer>(active_->nextHandle++);
    return VK_SUCCESS;
  }

  static void VKAPI_CALL DestroyBuffer(VkDevice, VkBuffer, const VkAllocationCallbacks*) {}

  static void VKAPI_CALL GetBufferMemoryRequirements(VkDevice, VkBuffer,
                                                     VkMemoryRequirements* requirements) {
    requirements->size = 4096;
    requirements->alignment = 16;
    requirements->memoryTypeBits = 1;
  }

  static VkResult VKAPI_CALL AllocateMemory(VkDevice, const VkMemoryAllocateInfo* info,
                                            const VkAllocationCallbacks*, VkDeviceMemory* memory) {
    active_->mappedAllocations.emplace_back(static_cast<size_t>(info->allocationSize), 0);
    *memory = FakeHandle<VkDeviceMemory>(active_->mappedAllocations.size());
    return VK_SUCCESS;
  }

  static void VKAPI_CALL FreeMemory(VkDevice, VkDeviceMemory, const VkAllocationCallbacks*) {}

  static VkResult VKAPI_CALL BindBufferMemory(VkDevice, VkBuffer, VkDeviceMemory, VkDeviceSize) {
    return VK_SUCCESS;
  }

  static VkResult VKAPI_CALL MapMemory(VkDevice, VkDeviceMemory memory, VkDeviceSize offset,
                                       VkDeviceSize, VkMemoryMapFlags, void** data) {
    const uintptr_t index = reinterpret_cast<uintptr_t>(memory);
    *data = active_->mappedAllocations[index - 1].data() + offset;
    return VK_SUCCESS;
  }

  static VkResult VKAPI_CALL AllocateCommandBuffers(VkDevice,
                                                    const VkCommandBufferAllocateInfo* info,
                                                    VkCommandBuffer* commandBuffers) {
    for (uint32_t i = 0; i < info->commandBufferCount; ++i) {
      commandBuffers[i] = FakeHandle<VkCommandBuffer>(active_->nextHandle++);
    }
    return VK_SUCCESS;
  }

  static void VKAPI_CALL FreeCommandBuffers(VkDevice, VkCommandPool, uint32_t count,
                                            const VkCommandBuffer* commandBuffers) {
    for (uint32_t i = 0; i < count; ++i) {
      active_->recordedEvents.erase(commandBuffers[i]);
    }
  }

  static VkResult VKAPI_CALL BeginCommandBuffer(VkCommandBuffer, const VkCommandBufferBeginInfo*) {
    return VK_SUCCESS;
  }

  static VkResult VKAPI_CALL EndCommandBuffer(VkCommandBuffer) { return VK_SUCCESS; }

  static void VKAPI_CALL CmdPipelineBarrier(VkCommandBuffer, VkPipelineStageFlags,
                                            VkPipelineStageFlags, VkDependencyFlags, uint32_t,
                                            const VkMemoryBarrier*, uint32_t,
                                            const VkBufferMemoryBarrier*, uint32_t,
                                            const VkImageMemoryBarrier*) {}

  static void VKAPI_CALL CmdCopyBufferToImage(VkCommandBuffer, VkBuffer, VkImage, VkImageLayout,
                                              uint32_t, const VkBufferImageCopy*) {}

  static void VKAPI_CALL CmdSetEvent(VkCommandBuffer commandBuffer, VkEvent event,
                                     VkPipelineStageFlags) {
    ++active_->cmdSetEventCalls;
    active_->recordedEvents[commandBuffer].push_back(event);
  }

  static VkResult VKAPI_CALL CreateFence(VkDevice, const VkFenceCreateInfo*,
                                         const VkAllocationCallbacks*, VkFence* fence) {
    *fence = FakeHandle<VkFence>(active_->nextHandle++);
    FencePlan plan;
    if (active_->nextFenceDelayIndex < active_->fenceDelays.size()) {
      plan.delay = active_->fenceDelays[active_->nextFenceDelayIndex++];
    }
    active_->fences[*fence] = std::move(plan);
    return VK_SUCCESS;
  }

  static void VKAPI_CALL DestroyFence(VkDevice, VkFence fence, const VkAllocationCallbacks*) {
    ++active_->fencesDestroyed;
    active_->fences.erase(fence);
  }

  static VkResult VKAPI_CALL WaitForFences(VkDevice, uint32_t fenceCount, const VkFence* fences,
                                           VkBool32, uint64_t timeoutNs) {
    if (fenceCount != 1) {
      return VK_ERROR_UNKNOWN;
    }
    auto it = active_->fences.find(fences[0]);
    if (it == active_->fences.end()) {
      return VK_SUCCESS;
    }
    FencePlan& plan = it->second;
    if (plan.signalled) {
      return VK_SUCCESS;
    }

    const std::chrono::nanoseconds step(timeoutNs);
    if (plan.delay.count() < 0) {
      // Stalled fence: sleep for the step and time out.
      if (step.count() > 0) {
        std::this_thread::sleep_for(step);
      }
      return VK_TIMEOUT;
    }

    const auto now = std::chrono::steady_clock::now();
    if (!plan.waitStartedAt.has_value()) {
      plan.waitStartedAt = now;
    }
    const auto targetTime = *plan.waitStartedAt + plan.delay;
    if (now >= targetTime) {
      completeFence(plan);
      return VK_SUCCESS;
    }

    const std::chrono::nanoseconds remaining =
        std::chrono::duration_cast<std::chrono::nanoseconds>(targetTime - now);
    if (step >= remaining) {
      std::this_thread::sleep_for(remaining);
      completeFence(plan);
      return VK_SUCCESS;
    }

    if (step.count() > 0) {
      std::this_thread::sleep_for(step);
    }
    if (std::chrono::steady_clock::now() >= targetTime) {
      completeFence(plan);
      return VK_SUCCESS;
    }
    return VK_TIMEOUT;
  }

  static VkResult VKAPI_CALL GetFenceStatus(VkDevice, VkFence fence) {
    auto it = active_->fences.find(fence);
    if (it == active_->fences.end() || it->second.signalled) {
      return VK_SUCCESS;
    }
    return VK_NOT_READY;
  }

  static VkResult VKAPI_CALL CreateEvent(VkDevice, const VkEventCreateInfo*,
                                         const VkAllocationCallbacks*, VkEvent* event) {
    *event = FakeHandle<VkEvent>(active_->nextHandle++);
    active_->eventSet[*event] = false;
    ++active_->eventsCreated;
    return VK_SUCCESS;
  }

  static void VKAPI_CALL DestroyEvent(VkDevice, VkEvent event, const VkAllocationCallbacks*) {
    ++active_->eventsDestroyed;
    active_->eventSet.erase(event);
  }

  static VkResult VKAPI_CALL ResetEvent(VkDevice, VkEvent event) {
    ++active_->eventsReset;
    active_->eventSet[event] = false;
    return VK_SUCCESS;
  }

  static VkResult VKAPI_CALL GetEventStatus(VkDevice, VkEvent event) {
    auto it = active_->eventSet.find(event);
    if (it != active_->eventSet.end() && it->second) {
      return VK_EVENT_SET;
    }
    return VK_EVENT_RESET;
  }

  static VkResult VKAPI_CALL QueueSubmit(VkQueue, uint32_t submitCount, const VkSubmitInfo* submits,
                                         VkFence fence) {
    if (fence != VK_NULL_HANDLE) {
      FencePlan& plan = active_->fences[fence];
      for (uint32_t i = 0; i < submitCount; ++i) {
        for (uint32_t j = 0; j < submits[i].commandBufferCount; ++j) {
          const VkCommandBuffer cmdBuf = submits[i].pCommandBuffers[j];
          if (auto found = active_->recordedEvents.find(cmdBuf);
              found != active_->recordedEvents.end()) {
            plan.events.insert(plan.events.end(), found->second.begin(), found->second.end());
          }
        }
      }
      if (plan.delay == std::chrono::milliseconds::zero()) {
        completeFence(plan);
      }
    }
    return VK_SUCCESS;
  }

  static VkResult VKAPI_CALL DeviceWaitIdle(VkDevice) { return VK_SUCCESS; }

  static void completeFence(FencePlan& plan) {
    plan.signalled = true;
    for (VkEvent event : plan.events) {
      active_->eventSet[event] = true;
    }
  }
};

FakeUploadVulkanHarness* FakeUploadVulkanHarness::active_ = nullptr;

Status WriteDummyTexture(VulkanDevice& device, const Texture& texture) {
  constexpr uint32_t kExtent = 4;
  const std::vector<uint8_t> texels(size_t{kTexelRowPitchAlignment} * kExtent, 0x42);
  return device.writeTexture(texture, texels,
                             TexelCopyBufferLayout{0, kTexelRowPitchAlignment, kExtent},
                             Extent2d{kExtent, kExtent});
}

/// Two sequential pending texture uploads that each complete within the stall bound, but whose
/// combined duration exceeds a single stall bound, must both finish during teardown because the
/// first upload's completion records queue progress and renews the stall bound for the second.
TEST(VulkanUploadTeardownTest, TwoSequentialUploadsExtendTeardownWaitProgress) {
  FakeUploadVulkanHarness harness;
  // Stall bound is 300 ms; each upload takes 180 ms (360 ms combined > 300 ms).
  harness.fenceDelays = {std::chrono::milliseconds(180), std::chrono::milliseconds(180)};

  const VulkanApi api = harness.makeApi();
  std::unique_ptr<VulkanDevice> device = VulkanDevice::CreateForTeardownTest(&api, 1, 2, 3);
  ASSERT_THAT(device, NotNull());
  device->setTeardownStallTimeoutForTest(std::chrono::milliseconds(300));

  const Texture texture = GetResultOrFail(
      device->createTexture(TextureDescriptor{"upload", Extent2d{4, 4}, TextureFormat::RGBA8Unorm,
                                              TextureUsage::CopyDst | TextureUsage::Sampled}));

  // Leave two uploads pending in `pendingUploads` via the post-submit timeout test seam.
  device->failNextTextureUploadForTest(VulkanDevice::UploadFailureModeForTest::AfterSubmit);
  ASSERT_THAT(WriteDummyTexture(*device, texture), IsGpuError(GpuErrorType::InvalidState));
  device->failNextTextureUploadForTest(VulkanDevice::UploadFailureModeForTest::AfterSubmit);
  ASSERT_THAT(WriteDummyTexture(*device, texture), IsGpuError(GpuErrorType::InvalidState));
  ASSERT_THAT(device->pendingTextureUploadCountForTest(), Eq(2u));

  // Teardown must prove both upload fences complete and destroy the native owner cleanly.
  device.reset();

  EXPECT_THAT(harness.cmdSetEventCalls, Eq(2))
      << "each staged texture upload must record a queue-progress event";
  EXPECT_THAT(harness.fencesDestroyed, Eq(2));
  EXPECT_TRUE(harness.deviceDestroyed)
      << "second upload-fence wait stalled instead of renewing its bound after the first upload "
         "completed";
  EXPECT_TRUE(harness.instanceDestroyed);
  EXPECT_THAT(harness.eventsDestroyed, Eq(harness.eventsCreated))
      << "every created queue-progress event must be destroyed on teardown";
  EXPECT_TRUE(harness.eventsDestroyedBeforeDevice);
  EXPECT_THAT(harness.eventsReset, Eq(2))
      << "both upload progress events must be retired cleanly on teardown";
}

/// A genuinely stalled second upload must still fail teardown within the stall bound after the
/// first upload completes, retaining the native graph rather than hanging forever.
TEST(VulkanUploadTeardownTest, StalledSecondUploadStillFailsTeardownWithinBound) {
  ASSERT_EXIT(
      ([&] {
        FakeUploadVulkanHarness harness;
        // First upload completes in 50 ms; second stalls forever.
        harness.fenceDelays = {std::chrono::milliseconds(50), std::chrono::milliseconds(-1)};

        const VulkanApi api = harness.makeApi();
        std::unique_ptr<VulkanDevice> device = VulkanDevice::CreateForTeardownTest(&api, 1, 2, 3);
        ASSERT_THAT(device, NotNull());
        device->setTeardownStallTimeoutForTest(std::chrono::milliseconds(80));

        const Texture texture = GetResultOrFail(device->createTexture(TextureDescriptor{
            "upload", Extent2d{4, 4}, TextureFormat::RGBA8Unorm, TextureUsage::CopyDst}));

        device->failNextTextureUploadForTest(VulkanDevice::UploadFailureModeForTest::AfterSubmit);
        ASSERT_THAT(WriteDummyTexture(*device, texture), IsGpuError(GpuErrorType::InvalidState));
        device->failNextTextureUploadForTest(VulkanDevice::UploadFailureModeForTest::AfterSubmit);
        ASSERT_THAT(WriteDummyTexture(*device, texture), IsGpuError(GpuErrorType::InvalidState));

        device.reset();

        EXPECT_FALSE(harness.deviceDestroyed);
        EXPECT_FALSE(harness.instanceDestroyed);
        EXPECT_THAT(VulkanDevice::CreateForTeardownTest(&api, 1, 2, 3), IsNull());
        std::exit(testing::Test::HasFailure() ? 1 : 0);
      }()),
      testing::ExitedWithCode(0), "");
}

/// Completed synchronous uploads retire their progress event back to the pool so repeated uploads
/// reuse events without leaking `VkEvent` handles.
TEST(VulkanUploadTeardownTest, SynchronousUploadsRetireAndReuseProgressEvents) {
  FakeUploadVulkanHarness harness;
  const VulkanApi api = harness.makeApi();
  std::unique_ptr<VulkanDevice> device = VulkanDevice::CreateForTeardownTest(&api, 1, 2, 3);
  ASSERT_THAT(device, NotNull());

  const Texture texture = GetResultOrFail(device->createTexture(TextureDescriptor{
      "upload", Extent2d{4, 4}, TextureFormat::RGBA8Unorm, TextureUsage::CopyDst}));

  ASSERT_THAT(WriteDummyTexture(*device, texture), IsOk());
  ASSERT_THAT(WriteDummyTexture(*device, texture), IsOk());
  ASSERT_THAT(device->pendingTextureUploadCountForTest(), Eq(0u));

  device.reset();

  EXPECT_THAT(harness.cmdSetEventCalls, Eq(2));
  EXPECT_THAT(harness.eventsCreated, Eq(1))
      << "the second sequential upload should reuse the first upload's retired event";
  EXPECT_THAT(harness.eventsReset, Eq(2));
  EXPECT_THAT(harness.eventsDestroyed, Eq(1));
  EXPECT_TRUE(harness.eventsDestroyedBeforeDevice);
  EXPECT_TRUE(harness.deviceDestroyed);
}

/// A pre-submit upload failure releases its unsubmitted progress event back to the pool.
TEST(VulkanUploadTeardownTest, PreSubmitUploadFailureReleasesProgressEvent) {
  FakeUploadVulkanHarness harness;
  const VulkanApi api = harness.makeApi();
  std::unique_ptr<VulkanDevice> device = VulkanDevice::CreateForTeardownTest(&api, 1, 2, 3);
  ASSERT_THAT(device, NotNull());

  const Texture texture = GetResultOrFail(device->createTexture(TextureDescriptor{
      "upload", Extent2d{4, 4}, TextureFormat::RGBA8Unorm, TextureUsage::CopyDst}));

  device->failNextTextureUploadForTest(VulkanDevice::UploadFailureModeForTest::BeforeSubmit);
  ASSERT_THAT(WriteDummyTexture(*device, texture), IsGpuError(GpuErrorType::InvalidState));
  ASSERT_THAT(WriteDummyTexture(*device, texture), IsOk());

  device.reset();

  EXPECT_THAT(harness.eventsCreated, Eq(1))
      << "an unsubmitted upload must return its acquired event to the pool";
  EXPECT_THAT(harness.eventsReset, Eq(2));
  EXPECT_THAT(harness.eventsDestroyed, Eq(1));
  EXPECT_TRUE(harness.eventsDestroyedBeforeDevice);
  EXPECT_TRUE(harness.deviceDestroyed);
}

}  // namespace
}  // namespace donner::gpu::vulkan
