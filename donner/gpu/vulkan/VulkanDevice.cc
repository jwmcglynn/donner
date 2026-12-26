/// @file
/// Vulkan backend lifecycle, device creation, serial waits, and diagnostics for
/// \c donner::gpu::vulkan::VulkanDevice.
///
/// Compiles against the hermetic Vulkan-Headers module on every platform; links against the
/// Vulkan loader (and executes) only where one exists. Vulkan 1.1 core only: classic
/// VkRenderPass/VkFramebuffer, per-submission fences, and conservative validation-clean
/// synchronization (see the class comment in VulkanDevice.h).

#include "donner/gpu/vulkan/VulkanDevice.h"

#include <vulkan/vulkan.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <format>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "donner/base/Utils.h"
#include "donner/gpu/DeviceLost.h"
#include "donner/gpu/ExclusiveUseCheck.h"
#include "donner/gpu/GpuLimits.h"
#include "donner/gpu/vulkan/VulkanBufferAllocator.h"
#include "donner/gpu/vulkan/VulkanDeviceInternal.h"
#include "donner/gpu/vulkan/VulkanLoader.h"
#include "donner/gpu/vulkan/VulkanQueueProgress.h"
#include "donner/gpu/vulkan/VulkanSwapchain.h"

namespace donner::gpu::vulkan {

std::optional<VulkanDevice::SystemCapabilities> VulkanDevice::QuerySystemCapabilities() {
  // Held like a creation: once a failed shutdown has closed creation, no new native object is
  // made, a transient instance included.
  Impl::AdmissionGate& gate = Impl::admissionGate();
  const std::lock_guard admission(gate.mutex);
  if (gate.closed) {
    return std::nullopt;
  }
  const internal::InstanceSetup setup = internal::CreateInstance();
  if (setup.loader == nullptr) {
    return std::nullopt;
  }
  const VulkanApi& api = setup.loader->api();

  // The same choice Create makes, so the limits are those of the device every Create opens.
  std::optional<SystemCapabilities> capabilities;
  VkPhysicalDevice physicalDevice = VK_NULL_HANDLE;
  uint32_t queueFamily = 0;
  if (internal::SelectGraphicsPhysicalDevice(api, setup.instance, physicalDevice, queueFamily)) {
    VkPhysicalDeviceProperties properties = {};
    api.vkGetPhysicalDeviceProperties(physicalDevice, &properties);
    capabilities =
        SystemCapabilities{.maxTextureDimension2D = std::min(properties.limits.maxImageDimension2D,
                                                             kMaxTextureDimension)};
  }
  api.vkDestroyInstance(setup.instance, nullptr);
  return capabilities;
}

std::unique_ptr<VulkanDevice> VulkanDevice::Create(std::shared_ptr<DeviceLostState> lostState) {
  return CreateImpl(false, false, {}, std::move(lostState));
}

std::unique_ptr<VulkanDevice> VulkanDevice::CreateWithTimelineSemaphoreForTest(
    std::shared_ptr<DeviceLostState> lostState) {
  return CreateImpl(true, false, {}, std::move(lostState));
}

std::unique_ptr<VulkanDevice> VulkanDevice::CreateWithPresentationSupport(
    std::span<const char* const> requiredInstanceExtensions,
    std::shared_ptr<DeviceLostState> lostState) {
  return CreateImpl(false, true, requiredInstanceExtensions, std::move(lostState));
}

std::shared_ptr<VulkanSharedRoot> VulkanDevice::CreateSharedRoot(
    std::shared_ptr<DeviceLostState> lostState) {
  return CreateRootImpl(false, false, {}, std::move(lostState));
}

std::shared_ptr<VulkanSharedRoot> VulkanDevice::CreateSharedRootWithPresentationSupport(
    std::span<const char* const> requiredInstanceExtensions,
    std::shared_ptr<DeviceLostState> lostState) {
  return CreateRootImpl(false, true, requiredInstanceExtensions, std::move(lostState));
}

std::unique_ptr<VulkanPresentationProbe> VulkanDevice::CreatePresentationProbe(
    std::span<const char* const> requiredInstanceExtensions,
    std::shared_ptr<DeviceLostState> lostState) {
  Impl::AdmissionGate& gate = Impl::admissionGate();
  const std::lock_guard admission(gate.mutex);
  if (gate.closed) {
    return nullptr;
  }
  std::unique_ptr<VulkanPresentationProbe::Impl> native =
      std::make_unique<VulkanPresentationProbe::Impl>();
  native->requiredExtensions.reserve(requiredInstanceExtensions.size());
  for (const char* extension : requiredInstanceExtensions) {
    if (extension == nullptr) {
      return nullptr;
    }
    native->requiredExtensions.emplace_back(extension);
  }
  std::vector<const char*> stableExtensions;
  stableExtensions.reserve(native->requiredExtensions.size());
  for (const std::string& extension : native->requiredExtensions) {
    stableExtensions.push_back(extension.c_str());
  }
  native->setup = internal::CreateInstance(true, stableExtensions);
  if (native->setup.loader == nullptr) {
    return nullptr;
  }
  native->lostState = lostState ? std::move(lostState) : std::make_shared<DeviceLostState>();
  return std::unique_ptr<VulkanPresentationProbe>(new VulkanPresentationProbe(std::move(native)));
}

std::shared_ptr<VulkanSharedRoot> VulkanDevice::CompletePresentationRoot(
    VulkanPresentationProbe& probe, uint64_t surfaceHandle) {
  Impl::AdmissionGate& gate = Impl::admissionGate();
  const std::lock_guard admission(gate.mutex);
  if (gate.closed || probe.impl_ == nullptr || probe.impl_->setup.instance == VK_NULL_HANDLE) {
    return nullptr;
  }
  internal::InstanceSetup& setup = probe.impl_->setup;
  const VulkanApi& api = setup.loader->api();
  const VkSurfaceKHR surface = internal::SurfaceFromHandle(surfaceHandle);
  VkPhysicalDevice physicalDevice = VK_NULL_HANDLE;
  uint32_t queueFamily = 0;
  if (!internal::SelectPresentablePhysicalDevice(api, setup.instance, surface,
                                                 setup.presentationExtensions,
                                       physicalDevice, queueFamily)) {
    return nullptr;
  }

  std::unique_ptr<VulkanSharedRoot::Impl> native = std::make_unique<VulkanSharedRoot::Impl>();
  native->loader = setup.loader;
  native->api = &api;
  native->physicalDevice = physicalDevice;
  native->queueFamilyIndex = queueFamily;
  native->debugMessengerAvailable = setup.debugMessengerAvailable;
  native->presentationEnabled = true;
  native->headlessSurfaceEnabled = setup.headlessSurfaceAvailable;
  native->lostState = probe.impl_->lostState;
  native->device =
      internal::CreateLogicalDevice(api, physicalDevice, queueFamily,
                                    setup.presentationExtensions, false,
                          true, native->fullDrawIndexUint32);
  if (native->device == VK_NULL_HANDLE) {
    return nullptr;
  }
  if (const Status status = internal::LoadDeviceEntryPoints(*native->loader, native->device, true);
      status.hasError()) {
    std::fprintf(stderr, "[donner::gpu::vulkan] %s\n", status.error().message.c_str());
    if (api.vkDestroyDevice == nullptr) {
      gate.closed = true;
      native->instance = setup.instance;
      setup.instance = VK_NULL_HANDLE;
      native.release();
    }
    return nullptr;
  }
  api.vkGetDeviceQueue(native->device, queueFamily, 0, &native->queue);
  api.vkGetPhysicalDeviceMemoryProperties(physicalDevice, &native->memoryProperties);
  VkPhysicalDeviceProperties properties = {};
  api.vkGetPhysicalDeviceProperties(physicalDevice, &properties);
  native->maxTextureDimension2D =
      std::min(properties.limits.maxImageDimension2D, kMaxTextureDimension);
  native->instance = setup.instance;
  setup.instance = VK_NULL_HANDLE;
  return std::shared_ptr<VulkanSharedRoot>(new VulkanSharedRoot(std::move(native)));
}

std::shared_ptr<VulkanSharedRoot> VulkanDevice::CreateSharedRootWithTimelineSemaphoreForTest(
    std::shared_ptr<DeviceLostState> lostState) {
  return CreateRootImpl(true, false, {}, std::move(lostState));
}

std::unique_ptr<VulkanDevice> VulkanDevice::CreateImpl(
    bool enableTimelineSemaphoreForTest, bool enablePresentation,
    std::span<const char* const> requiredInstanceExtensions,
    std::shared_ptr<DeviceLostState> lostState) {
  return CreateOverSharedRoot(CreateRootImpl(enableTimelineSemaphoreForTest, enablePresentation,
                                             requiredInstanceExtensions, std::move(lostState)));
}

std::shared_ptr<VulkanSharedRoot> VulkanDevice::CreateRootImpl(
    bool enableTimelineSemaphoreForTest, bool enablePresentation,
    std::span<const char* const> requiredInstanceExtensions,
    std::shared_ptr<DeviceLostState> lostState) {
  Impl::AdmissionGate& gate = Impl::admissionGate();
  const std::lock_guard admission(gate.mutex);
  if (gate.closed) {
    return nullptr;
  }
  internal::InstanceSetup setup =
      internal::CreateInstance(enablePresentation, requiredInstanceExtensions);
  if (setup.loader == nullptr) {
    return nullptr;
  }

  std::unique_ptr<VulkanSharedRoot::Impl> native = std::make_unique<VulkanSharedRoot::Impl>();
  native->loader = setup.loader;
  native->api = &setup.loader->api();
  native->instance = setup.instance;
  native->debugMessengerAvailable = setup.debugMessengerAvailable;
  native->presentationEnabled = enablePresentation;
  native->headlessSurfaceEnabled = setup.headlessSurfaceAvailable;
  native->lostState = lostState ? std::move(lostState) : std::make_shared<DeviceLostState>();
  const VulkanApi& api = *native->api;

  // Selection creates the one physical owner. Every runtime device opened over it uses the same
  // instance, logical device, queue and loss condition.
  if (!internal::SelectGraphicsPhysicalDevice(api, native->instance, native->physicalDevice,
                                    native->queueFamilyIndex)) {
    return nullptr;
  }
  native->device = internal::CreateLogicalDevice(api, native->physicalDevice,
                                                 native->queueFamilyIndex,
                                       setup.presentationExtensions, enableTimelineSemaphoreForTest,
                                       enablePresentation, native->fullDrawIndexUint32);
  if (native->device == VK_NULL_HANDLE) {
    return nullptr;
  }
  if (const Status status =
          internal::LoadDeviceEntryPoints(*native->loader, native->device, enablePresentation);
      status.hasError()) {
    std::fprintf(stderr, "[donner::gpu::vulkan] %s\n", status.error().message.c_str());
    if (api.vkDestroyDevice == nullptr) {
      // A broken loader gave us a device without a way to destroy it. Keep the entire native
      // ownership graph, including the parent instance and loader, alive until process exit.
      gate.closed = true;
      native.release();
    }
    return nullptr;
  }
  api.vkGetDeviceQueue(native->device, native->queueFamilyIndex, 0, &native->queue);
  api.vkGetPhysicalDeviceMemoryProperties(native->physicalDevice, &native->memoryProperties);
  VkPhysicalDeviceProperties properties = {};
  api.vkGetPhysicalDeviceProperties(native->physicalDevice, &properties);
  native->maxTextureDimension2D =
      std::min(properties.limits.maxImageDimension2D, kMaxTextureDimension);
  return std::shared_ptr<VulkanSharedRoot>(new VulkanSharedRoot(std::move(native)));
}

std::unique_ptr<VulkanDevice> VulkanDevice::CreateOverSharedRoot(
    const std::shared_ptr<VulkanSharedRoot>& root) {
  if (root == nullptr || root->impl_ == nullptr) {
    return nullptr;
  }
  Impl::AdmissionGate& gate = Impl::admissionGate();
  const std::lock_guard admission(gate.mutex);
  if (gate.closed) {
    return nullptr;
  }
  VulkanSharedRoot::Impl& native = *root->impl_;
  const VulkanApi& api = *native.api;
  VkCommandPool commandPool = VK_NULL_HANDLE;
  VkCommandPoolCreateInfo poolInfo = {};
  poolInfo.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
  poolInfo.queueFamilyIndex = native.queueFamilyIndex;
  if (api.vkCreateCommandPool(native.device, &poolInfo, nullptr, &commandPool) != VK_SUCCESS) {
    return nullptr;
  }

  std::unique_ptr<VulkanDevice> result(new VulkanDevice());
  Impl& impl = *result->impl_;
  impl.rootLoss = native.lostState;
  result->adoptLostState(impl.rootLoss);
  impl.nativeRoot = root;
  impl.executionMutex = &native.executionMutex;
  impl.queueMutex = &native.queueMutex;
  if (native.queueProgress == nullptr) {
    native.queueProgress = std::make_unique<VulkanQueueProgress>(api, native.device);
  }
  impl.queueProgress = native.queueProgress.get();
  impl.loader = native.loader;
  impl.api = native.api;
  impl.instance = native.instance;
  impl.physicalDevice = native.physicalDevice;
  impl.device = native.device;
  impl.queue = native.queue;
  impl.queueFamilyIndex = native.queueFamilyIndex;
  impl.commandPool = commandPool;
  impl.memoryProperties = native.memoryProperties;
  impl.fullDrawIndexUint32 = native.fullDrawIndexUint32;
  impl.presentationEnabled = native.presentationEnabled;
  impl.headlessSurfaceEnabled = native.headlessSurfaceEnabled;
  impl.bufferAllocator = std::make_unique<DedicatedBufferAllocator>(impl.memoryProperties);
  if (native.debugMessengerAvailable) {
    const internal::DebugMessengerHandles messenger =
        internal::CreateValidationMessenger(api, native.instance, impl.errorState.get());
    impl.destroyDebugMessengerFn = messenger.destroyFn;
    impl.debugMessenger = messenger.messenger;
  }
  return result;
}

VulkanDevice::VulkanDevice() : impl_(std::make_unique<Impl>()) {
  adoptLostState(impl_->rootLoss);
}

std::unique_ptr<VulkanDevice> VulkanDevice::CreateForTeardownTest(
    const VulkanApi* api, uint64_t instanceHandle, uint64_t deviceHandle,
    uint64_t commandPoolHandle, void (*onAdmission)(void*), void* admissionContext,
    std::shared_ptr<DeviceLostState> lostState) {
  Impl::AdmissionGate& gate = Impl::admissionGate();
  const std::lock_guard admission(gate.mutex);
  if (gate.closed) {
    return nullptr;
  }
  if (onAdmission) {
    onAdmission(admissionContext);
  }
  std::unique_ptr<VulkanDevice> result(new VulkanDevice());
  if (lostState) {
    result->impl_->rootLoss = lostState;
    result->adoptLostState(std::move(lostState));
  }
  result->impl_->testApi = *api;
  result->impl_->api = &*result->impl_->testApi;
  static_assert(sizeof(result->impl_->instance) == sizeof(instanceHandle));
  static_assert(sizeof(result->impl_->device) == sizeof(deviceHandle));
  static_assert(sizeof(result->impl_->commandPool) == sizeof(commandPoolHandle));
  std::memcpy(&result->impl_->instance, &instanceHandle, sizeof(instanceHandle));
  std::memcpy(&result->impl_->device, &deviceHandle, sizeof(deviceHandle));
  std::memcpy(&result->impl_->commandPool, &commandPoolHandle, sizeof(commandPoolHandle));
  result->impl_->memoryProperties.memoryTypeCount = 1;
  result->impl_->memoryProperties.memoryTypes[0].propertyFlags =
      VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
      VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
  result->impl_->bufferAllocator =
      std::make_unique<DedicatedBufferAllocator>(result->impl_->memoryProperties);
  if (result->impl_->api->vkCreateEvent != nullptr &&
      result->impl_->api->vkDestroyEvent != nullptr &&
      result->impl_->api->vkResetEvent != nullptr &&
      result->impl_->api->vkGetEventStatus != nullptr) {
    result->impl_->ownedTestQueueProgress =
        std::make_unique<VulkanQueueProgress>(*result->impl_->api, result->impl_->device);
    result->impl_->queueProgress = result->impl_->ownedTestQueueProgress.get();
  }
  return result;
}

bool VulkanDevice::CreateNativeObjectsForPresentationTest(
    const VulkanApi& api, bool enablePresentation,
    std::span<const char* const> requiredInstanceExtensions, uint64_t surfaceHandle) {
  Impl::AdmissionGate& gate = Impl::admissionGate();
  const std::lock_guard admission(gate.mutex);
  if (gate.closed) {
    return false;
  }
  bool debugUtilsEnabled = false;
  std::vector<const char*> instanceExtensions;
  const VkInstance instance = internal::CreateNativeInstance(
      api, enablePresentation, requiredInstanceExtensions, debugUtilsEnabled, instanceExtensions);
  if (instance == VK_NULL_HANDLE) {
    return false;
  }
  VkPhysicalDevice physicalDevice = VK_NULL_HANDLE;
  uint32_t queueFamily = 0;
  VkDevice device = VK_NULL_HANDLE;
  const bool selected =
      surfaceHandle == 0
          ? internal::SelectGraphicsPhysicalDevice(api, instance, physicalDevice, queueFamily)
          : internal::SelectPresentablePhysicalDevice(
                api, instance, internal::SurfaceFromHandle(surfaceHandle),
                                            instanceExtensions, physicalDevice, queueFamily);
  if (selected) {
    bool fullDrawIndexUint32 = false;
    device = internal::CreateLogicalDevice(api, physicalDevice, queueFamily, instanceExtensions,
                                           false,
                                 enablePresentation, fullDrawIndexUint32);
  }
  if (device != VK_NULL_HANDLE) {
    api.vkDestroyDevice(device, nullptr);
  }
  api.vkDestroyInstance(instance, nullptr);
  return device != VK_NULL_HANDLE;
}

void VulkanDevice::attachSurfaceForTeardownTest(std::unique_ptr<VulkanSwapchain> surface) {
  impl_->surfaces.push_back(std::move(surface));
}

void VulkanDevice::setTeardownStallTimeoutForTest(std::chrono::milliseconds timeout) {
  impl_->teardownStallTimeout = timeout;
}

void VulkanDevice::attachWorkForTeardownTest(bool upload, uint64_t fenceHandle,
                                             uint64_t commandBufferHandle) {
  VkFence fence;
  VkCommandBuffer commandBuffer;
  static_assert(sizeof(fence) == sizeof(fenceHandle));
  static_assert(sizeof(commandBuffer) == sizeof(commandBufferHandle));
  std::memcpy(&fence, &fenceHandle, sizeof(fence));
  std::memcpy(&commandBuffer, &commandBufferHandle, sizeof(commandBuffer));
  if (upload) {
    impl_->pendingUploads.push_back({fence, commandBuffer, {}, 0, std::nullopt});
  } else {
    Impl::InFlightSubmission submission;
    submission.serial = impl_->inFlight.size() + 1;
    submission.fence = fence;
    submission.commandBuffers.push_back(commandBuffer);
    impl_->inFlight.push_back(std::move(submission));
  }
}

VulkanSurfaceContext VulkanDevice::surfaceContextForTeardownTest() const {
  return impl_->surfaceContext();
}

VulkanDevice::~VulkanDevice() {
  resumeSubmissionsForTest();
  // A surface can outlive this object when teardown cannot prove its work finished, so none may
  // call back into it from here on.
  for (const std::unique_ptr<VulkanSwapchain>& surface : impl_->surfaces) {
    if (surface != nullptr) {
      surface->setQueueSubmissionCallback({});
    }
  }
  Impl::AdmissionGate& gate = Impl::admissionGate();
  const std::lock_guard admission(gate.mutex);
  if (!impl_->prepareForDestruction() || !impl_->teardown()) {
    Impl::quarantineUnderAdmissionLock(std::move(impl_), gate);
    std::fprintf(stderr,
                 "[donner::gpu::vulkan] shutdown incomplete; Vulkan disabled until restart\n");
    return;
  }
}

VulkanDevice::BufferWriteStats VulkanDevice::bufferWriteStatsForTest() const {
  DONNER_VULKAN_DEVICE_ENTRY();
  size_t retiredBuffers = 0;
  for (const Impl::InFlightSubmission& submission : impl_->inFlight) {
    retiredBuffers += submission.retiredBuffers.size();
  }
  return {impl_->pendingBufferWrites.size(),
          impl_->pendingBufferWriteBytes,
          impl_->inFlightBufferWriteBytes,
          impl_->bufferWriteStagingAllocations,
          impl_->submittedBufferWriteBatches,
          retiredBuffers,
          impl_->lostDeviceDrains};
}

void VulkanDevice::setBufferWriteByteBudgetForTest(uint64_t byteBudget) {
  DONNER_VULKAN_DEVICE_ENTRY();
  impl_->bufferWriteByteBudget = std::min(byteBudget, kMaxBufferByteSize);
}

void VulkanDevice::failNextSubmissionForTest(bool deviceLost) {
  DONNER_VULKAN_DEVICE_ENTRY();
  impl_->nextSubmissionFailure = deviceLost ? VK_ERROR_DEVICE_LOST : VK_ERROR_OUT_OF_HOST_MEMORY;
}

void VulkanDevice::setFenceWaitStepHookForTest(std::function<void()> hook) {
  DONNER_VULKAN_DEVICE_ENTRY();
  impl_->fenceWaitStepHookForTest = std::move(hook);
}

void VulkanDevice::setBeforeQueueSubmitHookForTest(std::function<void()> hook) {
  DONNER_VULKAN_DEVICE_ENTRY();
  impl_->beforeQueueSubmitHookForTest = std::move(hook);
}

VulkanDevice::NativeContextForTest VulkanDevice::nativeContextForTest() const {
  return {impl_->api, impl_->instance, impl_->device, impl_->queue, impl_->queueFamilyIndex};
}

uint64_t VulkanDevice::completedSerial() const {
  DONNER_VULKAN_DEVICE_ENTRY();
  // Single-threaded device (see the class comment): polling from a const accessor is safe, and
  // unique_ptr does not propagate const to the Impl.
  impl_->pollCompleted();
  return impl_->completedSerialValue;
}

bool VulkanDevice::onWaitForSerial(uint64_t serial, double timeoutSeconds) {
  DONNER_VULKAN_DEVICE_ENTRY();
  Impl& impl = *impl_;
  impl.pollCompleted();
  if (impl.hasError()) {
    return false;
  }
  if (impl.completedSerialValue >= serial) {
    return true;
  }
  // A root that any device over it declared lost will not finish this work: say so now rather
  // than spend the budget, which is also what keeps a caller from recording its own timeout.
  if (isLost()) {
    return false;
  }

  const Impl::InFlightSubmission* target = impl.firstInFlightThrough(serial);
  if (target == nullptr) {
    return false;  // Serial was never submitted.
  }
  const FenceProgressWait waited = impl.waitForFenceUnlessLost(target->fence, timeoutSeconds);
  if (waited.end == FenceProgressWaitEnd::Failed) {
    impl.recordFenceWaitFailure(waited.result, serial, target);
  }
  if (waited.end != FenceProgressWaitEnd::Signalled) {
    return false;
  }
  impl.pollCompleted();
  return !impl.hasError() && impl.completedSerialValue >= serial;
}

SerialWaitResult VulkanDevice::onWaitForSerialUnlessStalled(uint64_t serial,
                                                            std::chrono::milliseconds stallBound) {
  DONNER_VULKAN_DEVICE_ENTRY();
  Impl& impl = *impl_;
  const auto waitStart = impl.progressNow();
  const auto ended = [&impl, &waitStart](SerialWaitEnd end) {
    return SerialWaitResult{
        end, std::chrono::duration_cast<std::chrono::milliseconds>(impl.progressNow() - waitStart)};
  };
  // The same checks, in the same order, as onWaitForSerial.
  impl.pollCompleted();
  if (impl.hasError()) {
    return ended(SerialWaitEnd::Failed);
  }
  if (impl.completedSerialValue >= serial) {
    return ended(SerialWaitEnd::Completed);
  }
  if (isLost()) {
    return ended(SerialWaitEnd::Failed);
  }
  const Impl::InFlightSubmission* target = impl.firstInFlightThrough(serial);
  if (target == nullptr) {
    return ended(SerialWaitEnd::Failed);  // Serial was never submitted.
  }
  const FenceProgressWait waited = impl.waitForFenceWhileQueueProgresses(target->fence, stallBound);
  switch (waited.end) {
    case FenceProgressWaitEnd::Signalled: break;
    case FenceProgressWaitEnd::Stalled: return ended(SerialWaitEnd::Stalled);
    case FenceProgressWaitEnd::Failed:
      impl.recordFenceWaitFailure(waited.result, serial, target);
      return ended(SerialWaitEnd::Failed);
    case FenceProgressWaitEnd::RootLost: return ended(SerialWaitEnd::Failed);
  }
  impl.pollCompleted();
  return ended(!impl.hasError() && impl.completedSerialValue >= serial ? SerialWaitEnd::Completed
                                                                       : SerialWaitEnd::Failed);
}

std::optional<std::chrono::steady_clock::time_point> VulkanDevice::onLastProgress() {
  DONNER_VULKAN_DEVICE_ENTRY();
  if (impl_->queueProgress == nullptr) {
    return std::nullopt;
  }
  return impl_->queueProgress->observe();
}

Status VulkanDevice::setProgressClockForTest(
    std::function<std::chrono::steady_clock::time_point()> clock) {
  DONNER_VULKAN_DEVICE_ENTRY();
  if (impl_->queueProgress == nullptr) {
    return GpuError{GpuErrorType::InvalidState, "the device tracks no queue progress"};
  }
  impl_->queueProgress->setClockForTest(std::move(clock));
  return OkStatus();
}

Status VulkanDevice::pauseSubmissionsForTest() {
  DONNER_VULKAN_DEVICE_ENTRY();
  Impl& impl = *impl_;
  Impl::CommandBufferGate& gate = impl.commandBufferGate;
  if (gate.paused) {
    return OkStatus();
  }
  if (gate.semaphore == VK_NULL_HANDLE) {
    const auto create = reinterpret_cast<PFN_vkCreateSemaphore>(
        impl.api->vkGetDeviceProcAddr(impl.device, "vkCreateSemaphore"));
    gate.destroy = reinterpret_cast<PFN_vkDestroySemaphore>(
        impl.api->vkGetDeviceProcAddr(impl.device, "vkDestroySemaphore"));
    gate.signal = reinterpret_cast<PFN_vkSignalSemaphoreKHR>(
        impl.api->vkGetDeviceProcAddr(impl.device, "vkSignalSemaphoreKHR"));
    if (create == nullptr || gate.destroy == nullptr || gate.signal == nullptr) {
      return GpuError{GpuErrorType::Unsupported,
                      "pauseSubmissionsForTest needs a device with timeline semaphore support"};
    }
    VkSemaphoreTypeCreateInfoKHR type = {};
    type.sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO_KHR;
    type.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE_KHR;
    VkSemaphoreCreateInfo info = {};
    info.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
    info.pNext = &type;
    if (const VkResult result = create(impl.device, &info, nullptr, &gate.semaphore);
        result != VK_SUCCESS) {
      return internal::VkError("vkCreateSemaphore (pauseSubmissionsForTest)", result);
    }
  }
  gate.pausedAfter.store(gate.turns, std::memory_order_release);
  gate.paused = true;
  return OkStatus();
}

void VulkanDevice::releasePausedCommandBuffersForTest(uint64_t count) {
  const uint64_t pausedAfter = impl_->commandBufferGate.pausedAfter.load(std::memory_order_acquire);
  // Saturating: a count meant as "all of them" does not wrap past the turns handed out.
  constexpr uint64_t kAll = std::numeric_limits<uint64_t>::max();
  impl_->releaseGateThrough(count > kAll - pausedAfter ? kAll : pausedAfter + count);
}

void VulkanDevice::resumeSubmissionsForTest() {
  // Callable from a helper thread while the owner thread waits on paused work.
  Impl::CommandBufferGate& gate = impl_->commandBufferGate;
  gate.paused = false;
  impl_->releaseGateThrough(gate.turns);
}

Status VulkanDevice::waitForBufferAccess(uint64_t serial, std::string_view operation) {
  DONNER_VULKAN_DEVICE_ENTRY();
  const SerialWaitEnd end =
      waitForSerialUnlessStalled(serial, internal::kBusyBufferAccessStallTimeout).end;
  if (end == SerialWaitEnd::Completed) {
    return OkStatus();
  }
  const std::string error = lastErrorForTest();
  // A loss another device over the root declared leaves no error here; it is still a loss, not
  // a timeout. An error of this device's own, a driver-reported loss included, is reported as is.
  if (error.empty() && isLost()) {
    return GpuError{
        GpuErrorType::DeviceLost,
        std::format("{} cannot wait for submission {}: the device was lost", operation, serial)};
  }
  if (!error.empty()) {
    return GpuError{GpuErrorType::InvalidState, error};
  }
  return GpuError{GpuErrorType::InvalidState,
                  end == SerialWaitEnd::Stalled
                      ? std::format("{} gave up waiting for submission {}: the queue made no "
                                    "progress for {} ms",
                                    operation, serial,
                                    internal::kBusyBufferAccessStallTimeout.count())
                      : std::format("{} cannot wait for submission {}", operation, serial)};
}

Result<std::vector<uint8_t>> VulkanDevice::readBackBuffer(const Buffer& buffer) {
  DONNER_VULKAN_DEVICE_ENTRY();
  // Full handle validation (null, device identity, AND generation) through the base class, so a
  // stale handle whose slot was reused cannot read the replacement buffer.
  if (Status status = validateBufferHandleForBackend(buffer); status.hasError()) {
    return std::move(status).error();
  }
  const Impl::BufferRecord* record = internal::FindRecord(impl_->buffers, buffer.slotIndex());
  if (record == nullptr || record->allocation.mapped == nullptr) {
    return GpuError{GpuErrorType::InvalidHandle,
                    std::format("buffer handle (slot {}) does not name a live Vulkan buffer",
                                buffer.slotIndex())};
  }

  const uint64_t lastUse = std::max(bufferLastUseSerial(buffer.slotIndex()), record->uploadSerial);
  if (Status status = waitForBufferAccess(lastUse, "readBackBuffer"); status.hasError()) {
    return std::move(status).error();
  }

  const uint8_t* contents = static_cast<const uint8_t*>(record->allocation.mapped);
  return std::vector<uint8_t>(contents, contents + record->byteSize);
}

Result<VulkanDevice::TrackedTextureLayout> VulkanDevice::trackedTextureLayoutForTest(
    const Texture& texture) const {
  DONNER_VULKAN_DEVICE_ENTRY();
  if (Status status = validateTextureHandleForBackend(texture); status.hasError()) {
    return std::move(status).error();
  }
  const Impl::TextureRecord* record = internal::FindRecord(impl_->textures, texture.slotIndex());
  if (record == nullptr) {
    return GpuError{GpuErrorType::InvalidHandle,
                    std::format("texture handle (slot {}) does not name a live Vulkan image",
                                texture.slotIndex())};
  }
  switch (impl_->syncStates.stateOf(texture.slotIndex()).layout) {
    case VK_IMAGE_LAYOUT_UNDEFINED: return TrackedTextureLayout::Undefined;
    case VK_IMAGE_LAYOUT_GENERAL: return TrackedTextureLayout::General;
    case VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL: return TrackedTextureLayout::ShaderReadOnly;
    case VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL: return TrackedTextureLayout::TransferSrc;
    case VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL: return TrackedTextureLayout::TransferDst;
    case VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL: return TrackedTextureLayout::ColorAttachment;
    default: return TrackedTextureLayout::Other;
  }
}

Result<bool> VulkanDevice::hasNativeViewForTest(const TextureView& view) const {
  DONNER_VULKAN_DEVICE_ENTRY();
  if (Status status = validateTextureViewHandleForBackend(view); status.hasError()) {
    return std::move(status).error();
  }
  const Impl::TextureViewRecord* record =
      internal::FindRecord(impl_->textureViews, view.slotIndex());
  if (record == nullptr) {
    return GpuError{GpuErrorType::InvalidHandle,
                    std::format("texture view handle (slot {}) does not name a live Vulkan view",
                                view.slotIndex())};
  }
  return record->view != VK_NULL_HANDLE;
}

void VulkanDevice::setImageBarrierRecordingForTest(bool enabled) {
  DONNER_VULKAN_DEVICE_ENTRY();
  if (enabled) {
    impl_->recordedBarriers.emplace();
  } else {
    impl_->recordedBarriers.reset();
  }
}

std::vector<VulkanDevice::RecordedImageBarrierForTest> VulkanDevice::recordedImageBarriersForTest()
    const {
  DONNER_VULKAN_DEVICE_ENTRY();
  return impl_->recordedBarriers.value_or(std::vector<RecordedImageBarrierForTest>{});
}

void VulkanDevice::failNextTextureUploadForTest(UploadFailureModeForTest mode) {
  DONNER_VULKAN_DEVICE_ENTRY();
  impl_->uploadFailureMode = mode;
}

size_t VulkanDevice::pendingTextureUploadCountForTest() const {
  DONNER_VULKAN_DEVICE_ENTRY();
  return impl_->pendingUploads.size();
}

void VulkanDevice::deferTextureUploadPollingForTest(bool defer) {
  DONNER_VULKAN_DEVICE_ENTRY();
  impl_->deferUploadPolling = defer;
}

bool VulkanDevice::supportsFullIndexRange(IndexFormat format) const {
  DONNER_VULKAN_DEVICE_ENTRY();
  return format != IndexFormat::Uint32 || impl_->fullDrawIndexUint32;
}

void VulkanDevice::disableFullUint32IndexRangeForTest() {
  DONNER_VULKAN_DEVICE_ENTRY();
  impl_->fullDrawIndexUint32 = false;
}

bool VulkanDevice::ChecksExclusiveUseForTest() {
  return Device::ChecksExclusiveUseForTest();
}

std::string VulkanDevice::lastErrorForTest() const {
  return impl_->errorMessage();
}

std::string VulkanDevice::queueProgressDiagnosticForTest() const {
  DONNER_VULKAN_DEVICE_ENTRY();
  if (impl_->queueProgress == nullptr) {
    return "queue_progress=unavailable";
  }
  return internal::DescribeQueueProgress(impl_->queueProgress->snapshot());
}


}  // namespace donner::gpu::vulkan
