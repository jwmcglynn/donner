/// @file
/// Vulkan device selection, instance setup, format/enum conversions, and shared-root wrappers.

#include "donner/gpu/vulkan/VulkanDeviceInternal.h"

#include <vulkan/vulkan.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <format>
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
#include "donner/gpu/vulkan/VulkanLoader.h"
#include "donner/gpu/vulkan/VulkanQueueProgress.h"
#include "donner/gpu/vulkan/VulkanResourceState.h"

namespace donner::gpu::vulkan {

namespace internal {

/// Only these submission errors guarantee that resources and synchronization are unchanged.
bool SubmissionWasRejected(VkResult result) {
  return result == VK_ERROR_OUT_OF_HOST_MEMORY || result == VK_ERROR_OUT_OF_DEVICE_MEMORY;
}

/// Device loss from a completion operation has the same completion guarantee as success.
bool CompletionWasProven(VkResult result) {
  return result == VK_SUCCESS || result == VK_ERROR_DEVICE_LOST;
}

/// Validation layer enabled when the loader enumerates it (CI installs it explicitly; plain
/// driver installs usually do not have it, and it is skipped silently then).
constexpr const char* kValidationLayerName = "VK_LAYER_KHRONOS_validation";

/// Builds a fail-closed \ref GpuError for a failed Vulkan call.
GpuError VkError(std::string_view what, VkResult result) {
  return GpuError{GpuErrorType::InvalidState,
                  std::format("{} failed with {}", what, VkResultToString(result))};
}

std::string DescribeMarker(const std::optional<VulkanQueueProgressMarker>& marker) {
  return marker
             ? std::format("queue#{} device={} serial={} command_buffer={}", marker->queueOrdinal,
                           marker->deviceId, marker->submissionSerial, marker->commandBufferIndex)
             : "none";
}

std::string DescribeQueueProgress(const VulkanQueueProgressSnapshot& progress) {
  return std::format(
      "last_completed=[{}] first_pending=[{}] last_loss_retired=[{}] pending={} "
      "loss_retired={}",
      DescribeMarker(progress.lastCompleted), DescribeMarker(progress.firstPending),
      DescribeMarker(progress.lastLossRetired), progress.pendingCount, progress.lossRetiredCount);
}

VkFormat ToVkFormat(TextureFormat format) {
  switch (format) {
    case TextureFormat::RGBA8Unorm: return VK_FORMAT_R8G8B8A8_UNORM;
    case TextureFormat::BGRA8Unorm: return VK_FORMAT_B8G8R8A8_UNORM;
    case TextureFormat::R8Unorm: return VK_FORMAT_R8_UNORM;
    case TextureFormat::RGBA32Float: return VK_FORMAT_R32G32B32A32_SFLOAT;
  }
  UTILS_RELEASE_ASSERT_MSG(false, "validated TextureFormat out of range");
  return VK_FORMAT_R8G8B8A8_UNORM;
}

VkFilter ToVkFilter(FilterMode mode) {
  switch (mode) {
    case FilterMode::Nearest: return VK_FILTER_NEAREST;
    case FilterMode::Linear: return VK_FILTER_LINEAR;
  }
  UTILS_RELEASE_ASSERT_MSG(false, "validated FilterMode out of range");
  return VK_FILTER_NEAREST;
}

VkSamplerAddressMode ToVkAddressMode(AddressMode mode) {
  switch (mode) {
    case AddressMode::ClampToEdge: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    case AddressMode::Repeat: return VK_SAMPLER_ADDRESS_MODE_REPEAT;
  }
  UTILS_RELEASE_ASSERT_MSG(false, "validated AddressMode out of range");
  return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
}

VkFormat ToVkVertexFormat(VertexFormat format) {
  switch (format) {
    case VertexFormat::Float32x2: return VK_FORMAT_R32G32_SFLOAT;
    case VertexFormat::Float32x4: return VK_FORMAT_R32G32B32A32_SFLOAT;
    case VertexFormat::Uint32: return VK_FORMAT_R32_UINT;
  }
  UTILS_RELEASE_ASSERT_MSG(false, "validated VertexFormat out of range");
  return VK_FORMAT_R32G32_SFLOAT;
}

VkVertexInputRate ToVkInputRate(VertexStepMode mode) {
  switch (mode) {
    case VertexStepMode::Vertex: return VK_VERTEX_INPUT_RATE_VERTEX;
    case VertexStepMode::Instance: return VK_VERTEX_INPUT_RATE_INSTANCE;
  }
  UTILS_RELEASE_ASSERT_MSG(false, "validated VertexStepMode out of range");
  return VK_VERTEX_INPUT_RATE_VERTEX;
}

VkPrimitiveTopology ToVkTopology(PrimitiveTopology topology) {
  switch (topology) {
    case PrimitiveTopology::TriangleList: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    case PrimitiveTopology::TriangleStrip: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;
  }
  UTILS_RELEASE_ASSERT_MSG(false, "validated PrimitiveTopology out of range");
  return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
}

VkCullModeFlags ToVkCullMode(CullMode mode) {
  switch (mode) {
    case CullMode::None: return VK_CULL_MODE_NONE;
    case CullMode::Back: return VK_CULL_MODE_BACK_BIT;
  }
  UTILS_RELEASE_ASSERT_MSG(false, "validated CullMode out of range");
  return VK_CULL_MODE_NONE;
}

VkBlendFactor ToVkBlendFactor(BlendFactor factor) {
  switch (factor) {
    case BlendFactor::Zero: return VK_BLEND_FACTOR_ZERO;
    case BlendFactor::One: return VK_BLEND_FACTOR_ONE;
    case BlendFactor::SrcAlpha: return VK_BLEND_FACTOR_SRC_ALPHA;
    case BlendFactor::OneMinusSrcAlpha: return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    case BlendFactor::OneMinusDstAlpha: return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
  }
  UTILS_RELEASE_ASSERT_MSG(false, "validated BlendFactor out of range");
  return VK_BLEND_FACTOR_ZERO;
}

VkBlendOp ToVkBlendOp(BlendOperation operation) {
  switch (operation) {
    case BlendOperation::Add: return VK_BLEND_OP_ADD;
    case BlendOperation::Max: return VK_BLEND_OP_MAX;
  }
  UTILS_RELEASE_ASSERT_MSG(false, "validated BlendOperation out of range");
  return VK_BLEND_OP_ADD;
}

VkColorComponentFlags ToVkColorWriteMask(ColorWriteMask mask) {
  VkColorComponentFlags result = 0;
  if (HasAllFlags(mask, ColorWriteMask::Red)) {
    result |= VK_COLOR_COMPONENT_R_BIT;
  }
  if (HasAllFlags(mask, ColorWriteMask::Green)) {
    result |= VK_COLOR_COMPONENT_G_BIT;
  }
  if (HasAllFlags(mask, ColorWriteMask::Blue)) {
    result |= VK_COLOR_COMPONENT_B_BIT;
  }
  if (HasAllFlags(mask, ColorWriteMask::Alpha)) {
    result |= VK_COLOR_COMPONENT_A_BIT;
  }
  return result;
}

VkAttachmentLoadOp ToVkLoadOp(LoadOp op) {
  switch (op) {
    case LoadOp::Clear: return VK_ATTACHMENT_LOAD_OP_CLEAR;
    case LoadOp::Load: return VK_ATTACHMENT_LOAD_OP_LOAD;
  }
  UTILS_RELEASE_ASSERT_MSG(false, "validated LoadOp out of range");
  return VK_ATTACHMENT_LOAD_OP_CLEAR;
}

VkAttachmentStoreOp ToVkStoreOp(StoreOp op) {
  switch (op) {
    case StoreOp::Store: return VK_ATTACHMENT_STORE_OP_STORE;
    case StoreOp::Discard: return VK_ATTACHMENT_STORE_OP_DONT_CARE;
  }
  UTILS_RELEASE_ASSERT_MSG(false, "validated StoreOp out of range");
  return VK_ATTACHMENT_STORE_OP_STORE;
}

VkDescriptorType ToVkDescriptorType(BindingType type) {
  switch (type) {
    case BindingType::UniformBuffer: return VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
    case BindingType::ReadOnlyStorageBuffer: return VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    case BindingType::SampledTexture2dFloat:
    case BindingType::SampledTexture2dUnfilterableFloat: return VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
    case BindingType::FilteringSampler: return VK_DESCRIPTOR_TYPE_SAMPLER;
    case BindingType::WriteOnlyStorageTexture2d: return VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
  }
  UTILS_RELEASE_ASSERT_MSG(false, "validated BindingType out of range");
  return VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
}

VkShaderStageFlags ToVkShaderStages(ShaderStage visibility) {
  VkShaderStageFlags result = 0;
  if (HasAllFlags(visibility, ShaderStage::Vertex)) {
    result |= VK_SHADER_STAGE_VERTEX_BIT;
  }
  if (HasAllFlags(visibility, ShaderStage::Fragment)) {
    result |= VK_SHADER_STAGE_FRAGMENT_BIT;
  }
  if (HasAllFlags(visibility, ShaderStage::Compute)) {
    result |= VK_SHADER_STAGE_COMPUTE_BIT;
  }
  return result;
}

VkBufferUsageFlags ToVkBufferUsage(BufferUsage usage) {
  VkBufferUsageFlags result = 0;
  if (HasAllFlags(usage, BufferUsage::Vertex)) {
    result |= VK_BUFFER_USAGE_VERTEX_BUFFER_BIT;
  }
  if (HasAllFlags(usage, BufferUsage::Index)) {
    result |= VK_BUFFER_USAGE_INDEX_BUFFER_BIT;
  }
  if (HasAllFlags(usage, BufferUsage::Uniform)) {
    result |= VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT;
  }
  if (HasAllFlags(usage, BufferUsage::Storage)) {
    result |= VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
  }
  if (HasAllFlags(usage, BufferUsage::CopySrc)) {
    result |= VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
  }
  if (HasAllFlags(usage, BufferUsage::CopyDst)) {
    result |= VK_BUFFER_USAGE_TRANSFER_DST_BIT;
  }
  // MapRead has no VkBufferUsageFlags equivalent: readability is a memory property, and every
  // buffer this backend allocates is host-visible (see the class comment).
  return result;
}

VkImageUsageFlags ToVkImageUsage(TextureUsage usage) {
  VkImageUsageFlags result = 0;
  if (HasAllFlags(usage, TextureUsage::RenderAttachment)) {
    result |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
  }
  if (HasAllFlags(usage, TextureUsage::Sampled)) {
    result |= VK_IMAGE_USAGE_SAMPLED_BIT;
  }
  if (HasAllFlags(usage, TextureUsage::CopySrc)) {
    result |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
  }
  if (HasAllFlags(usage, TextureUsage::CopyDst)) {
    result |= VK_IMAGE_USAGE_TRANSFER_DST_BIT;
  }
  if (HasAllFlags(usage, TextureUsage::StorageBinding)) {
    result |= VK_IMAGE_USAGE_STORAGE_BIT;
  }
  return result;
}

/// Finds a memory type index compatible with \p typeBits carrying all \p required property
/// flags, or empty if none exists.
std::optional<uint32_t> FindMemoryType(const VkPhysicalDeviceMemoryProperties& properties,
                                       uint32_t typeBits, VkMemoryPropertyFlags required) {
  for (uint32_t i = 0; i < properties.memoryTypeCount; ++i) {
    if ((typeBits & (1u << i)) != 0 &&
        (properties.memoryTypes[i].propertyFlags & required) == required) {
      return i;
    }
  }
  return std::nullopt;
}

/// The full color subresource range of a single-mip, single-layer 2D image.
VkImageSubresourceRange FullColorRange() {
  VkImageSubresourceRange range = {};
  range.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
  range.baseMipLevel = 0;
  range.levelCount = 1;
  range.baseArrayLayer = 0;
  range.layerCount = 1;
  return range;
}

/// Debug-utils messenger callback: latches validation ERROR-severity messages into the device
/// error state, so tests observe validation findings as red assertions instead of log lines.
VKAPI_ATTR VkBool32 VKAPI_CALL ValidationMessengerCallback(
    VkDebugUtilsMessageSeverityFlagBitsEXT severity, VkDebugUtilsMessageTypeFlagsEXT /*types*/,
    const VkDebugUtilsMessengerCallbackDataEXT* callbackData, void* userData) {
  if ((severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT) != 0 && userData != nullptr) {
    static_cast<ErrorState*>(userData)->record(std::format(
        "Vulkan validation error: {}",
        (callbackData != nullptr && callbackData->pMessage != nullptr) ? callbackData->pMessage
                                                                       : "(no message)"));
  }
  return VK_FALSE;
}

/// Records the image barrier \p params describes. The parameters come from the resource-state
/// model, which is where the decision of what to wait on and what to make visible lives; this
/// only turns that decision into the Vulkan call.
/// @param api Resolved device entry points.
/// @param commandBuffer Command buffer to record into.
/// @param image Image whose layout changes.
/// @param params Derived barrier parameters.
void RecordImageBarrier(const VulkanApi& api, VkCommandBuffer commandBuffer, VkImage image,
                        const ImageBarrierParams& params) {
  VkImageMemoryBarrier barrier = {};
  barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
  barrier.srcAccessMask = params.srcAccess;
  barrier.dstAccessMask = params.dstAccess;
  barrier.oldLayout = params.oldLayout;
  barrier.newLayout = params.newLayout;
  barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  barrier.image = image;
  barrier.subresourceRange = FullColorRange();
  api.vkCmdPipelineBarrier(commandBuffer, params.srcStage, params.dstStage, 0, 0, nullptr, 0,
                           nullptr, 1, &barrier);
}

/// Returns the Khronos validation layer if the loader enumerates it, otherwise an empty list.
/// @param api Resolved global entry points.
std::vector<const char*> EnumerateValidationLayer(const VulkanApi& api) {
  std::vector<const char*> enabledLayers;
  uint32_t layerCount = 0;
  if (api.vkEnumerateInstanceLayerProperties(&layerCount, nullptr) == VK_SUCCESS &&
      layerCount > 0) {
    std::vector<VkLayerProperties> layers(layerCount);
    if (api.vkEnumerateInstanceLayerProperties(&layerCount, layers.data()) == VK_SUCCESS) {
      for (const VkLayerProperties& layer : layers) {
        if (std::strcmp(layer.layerName, kValidationLayerName) == 0) {
          enabledLayers.push_back(kValidationLayerName);
          break;
        }
      }
    }
  }
  return enabledLayers;
}

/// Returns the debug-utils extension when it is enumerated and the validation layer is active,
/// otherwise an empty list. The messenger only has anything to report alongside validation.
/// @param api Resolved global entry points.
/// @param validationLayerEnabled True when the validation layer will be enabled.
std::vector<const char*> EnumerateDebugUtilsExtension(const VulkanApi& api,
                                                      bool validationLayerEnabled) {
  std::vector<const char*> enabledExtensions;
  if (!validationLayerEnabled) {
    return enabledExtensions;
  }
  uint32_t extensionCount = 0;
  if (api.vkEnumerateInstanceExtensionProperties(nullptr, &extensionCount, nullptr) == VK_SUCCESS &&
      extensionCount > 0) {
    std::vector<VkExtensionProperties> extensions(extensionCount);
    if (api.vkEnumerateInstanceExtensionProperties(nullptr, &extensionCount, extensions.data()) ==
        VK_SUCCESS) {
      for (const VkExtensionProperties& extension : extensions) {
        if (std::strcmp(extension.extensionName, VK_EXT_DEBUG_UTILS_EXTENSION_NAME) == 0) {
          enabledExtensions.push_back(VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
          break;
        }
      }
    }
  }
  return enabledExtensions;
}

/// Environment variable that, when set to `1`, makes device selection refuse software (CPU-type)
/// physical devices. A lane that exists to test a hardware GPU sets it, so a test that silently
/// fell back to a software rasterizer fails instead of passing on the wrong adapter.
constexpr const char* kRequireHardwareGpuEnv = "DONNER_REQUIRE_HARDWARE_GPU";

/// Whether \p candidate may serve this process: always, unless the environment requires a hardware
/// adapter and the candidate is a CPU-type device. A refusal is reported on stderr with the device
/// name, so a failing lane names the adapter it refused.
bool CandidateMeetsAdapterRequirement(const VulkanApi& api, VkPhysicalDevice candidate) {
  const char* required = std::getenv(kRequireHardwareGpuEnv);
  if (required == nullptr || std::string_view(required) != "1") {
    return true;
  }
  VkPhysicalDeviceProperties properties = {};
  api.vkGetPhysicalDeviceProperties(candidate, &properties);
  if (properties.deviceType != VK_PHYSICAL_DEVICE_TYPE_CPU) {
    return true;
  }
  std::fprintf(stderr, "[donner::gpu::vulkan] %s=1 refuses the software Vulkan device \"%s\"\n",
               kRequireHardwareGpuEnv, properties.deviceName);
  return false;
}

/// Selects the first enumerated physical device with the target API version and a graphics queue
/// family that meets the adapter requirement. Returns false when none qualifies.
/// @param instance Instance to enumerate.
/// @param selectedDevice Set to the chosen physical device on success.
/// @param selectedQueueFamily Set to the chosen graphics queue family index on success.
bool SelectGraphicsPhysicalDevice(const VulkanApi& api, VkInstance instance,
                                  VkPhysicalDevice& selectedDevice, uint32_t& selectedQueueFamily) {
  uint32_t deviceCount = 0;
  if (api.vkEnumeratePhysicalDevices(instance, &deviceCount, nullptr) != VK_SUCCESS ||
      deviceCount == 0) {
    return false;
  }
  std::vector<VkPhysicalDevice> physicalDevices(deviceCount);
  if (api.vkEnumeratePhysicalDevices(instance, &deviceCount, physicalDevices.data()) !=
      VK_SUCCESS) {
    return false;
  }

  for (VkPhysicalDevice candidate : physicalDevices) {
    VkPhysicalDeviceProperties properties = {};
    api.vkGetPhysicalDeviceProperties(candidate, &properties);
    if (properties.apiVersion < kTargetApiVersion ||
        !CandidateMeetsAdapterRequirement(api, candidate)) {
      continue;
    }

    uint32_t familyCount = 0;
    api.vkGetPhysicalDeviceQueueFamilyProperties(candidate, &familyCount, nullptr);
    std::vector<VkQueueFamilyProperties> families(familyCount);
    api.vkGetPhysicalDeviceQueueFamilyProperties(candidate, &familyCount, families.data());
    for (uint32_t familyIndex = 0; familyIndex < familyCount; ++familyIndex) {
      if ((families[familyIndex].queueFlags & VK_QUEUE_GRAPHICS_BIT) != 0) {
        selectedDevice = candidate;
        selectedQueueFamily = familyIndex;
        return true;
      }
    }
  }
  return false;
}

const char* SelectMaintenanceExtension(const VulkanApi& api,
                                       std::span<const char* const> instanceExtensions,
                                       VkPhysicalDevice physicalDevice);

enum class CandidateFormatSupport { Usable, Unusable, TerminalFailure };

bool SurfaceQueryFailureIsTerminal(VkResult result) {
  return result == VK_ERROR_SURFACE_LOST_KHR || result == VK_ERROR_OUT_OF_HOST_MEMORY;
}

CandidateFormatSupport QueryCandidateSurfaceFormat(const VulkanApi& api,
                                                   VkPhysicalDevice physicalDevice,
                                                   VkSurfaceKHR surface) {
  if (api.vkGetPhysicalDeviceSurfaceFormatsKHR == nullptr) {
    return CandidateFormatSupport::Unusable;
  }
  uint32_t count = 0;
  VkResult result =
      api.vkGetPhysicalDeviceSurfaceFormatsKHR(physicalDevice, surface, &count, nullptr);
  if (SurfaceQueryFailureIsTerminal(result)) {
    return CandidateFormatSupport::TerminalFailure;
  }
  if (result != VK_SUCCESS || count == 0) {
    return CandidateFormatSupport::Unusable;
  }
  std::vector<VkSurfaceFormatKHR> nativeFormats(count);
  result = api.vkGetPhysicalDeviceSurfaceFormatsKHR(physicalDevice, surface, &count,
                                                    nativeFormats.data());
  if (SurfaceQueryFailureIsTerminal(result)) {
    return CandidateFormatSupport::TerminalFailure;
  }
  if (result != VK_SUCCESS) {
    return CandidateFormatSupport::Unusable;
  }
  const std::vector<TextureFormat> formats = RuntimeSurfaceFormatsForTest(nativeFormats);
  return std::ranges::any_of(formats,
                             [](TextureFormat format) {
                               return format == TextureFormat::BGRA8Unorm ||
                                      format == TextureFormat::RGBA8Unorm;
                             })
             ? CandidateFormatSupport::Usable
             : CandidateFormatSupport::Unusable;
}

/// Rejects a candidate before logical-device creation if any mandatory feature is absent.
bool CandidateHasPresentationFeatures(const VulkanApi& api,
                                      std::span<const char* const> instanceExtensions,
                                      VkPhysicalDevice candidate) {
  VkPhysicalDeviceProperties properties = {};
  api.vkGetPhysicalDeviceProperties(candidate, &properties);
  if (properties.apiVersion < kTargetApiVersion ||
      SelectMaintenanceExtension(api, instanceExtensions, candidate) == nullptr) {
    return false;
  }
  VkPhysicalDeviceFeatures features = {};
  api.vkGetPhysicalDeviceFeatures(candidate, &features);
  if (features.robustBufferAccess != VK_TRUE) {
    return false;
  }
  VkPhysicalDeviceSwapchainMaintenance1FeaturesEXT maintenance = {};
  maintenance.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SWAPCHAIN_MAINTENANCE_1_FEATURES_EXT;
  VkPhysicalDeviceFeatures2 features2 = {};
  features2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
  features2.pNext = &maintenance;
  api.vkGetPhysicalDeviceFeatures2(candidate, &features2);
  return maintenance.swapchainMaintenance1 == VK_TRUE;
}

enum class CandidateQueueSupport { Unusable, Selected, TerminalFailure };

/// Returns one graphics queue that presents a runtime-supported format, or why this candidate
/// cannot serve the surface. @param selectedQueueFamily Set only on Selected.
CandidateQueueSupport ProbeCandidatePresentingQueue(const VulkanApi& api,
                                                    VkPhysicalDevice candidate,
                                                    VkSurfaceKHR surface,
                                                    uint32_t& selectedQueueFamily) {
  uint32_t familyCount = 0;
  api.vkGetPhysicalDeviceQueueFamilyProperties(candidate, &familyCount, nullptr);
  std::vector<VkQueueFamilyProperties> families(familyCount);
  api.vkGetPhysicalDeviceQueueFamilyProperties(candidate, &familyCount, families.data());
  for (uint32_t familyIndex = 0; familyIndex < familyCount; ++familyIndex) {
    if ((families[familyIndex].queueFlags & VK_QUEUE_GRAPHICS_BIT) == 0) {
      continue;
    }
    VkBool32 supported = VK_FALSE;
    const VkResult result =
        api.vkGetPhysicalDeviceSurfaceSupportKHR(candidate, familyIndex, surface, &supported);
    if (SurfaceQueryFailureIsTerminal(result)) {
      return CandidateQueueSupport::TerminalFailure;
    }
    if (result != VK_SUCCESS || supported != VK_TRUE) {
      continue;
    }
    const CandidateFormatSupport format = QueryCandidateSurfaceFormat(api, candidate, surface);
    if (format == CandidateFormatSupport::TerminalFailure) {
      return CandidateQueueSupport::TerminalFailure;
    }
    if (format != CandidateFormatSupport::Usable) {
      return CandidateQueueSupport::Unusable;
    }
    selectedQueueFamily = familyIndex;
    return CandidateQueueSupport::Selected;
  }
  return CandidateQueueSupport::Unusable;
}

std::vector<VkPhysicalDevice> EnumeratePhysicalDevicesForSurface(const VulkanApi& api,
                                                                 VkInstance instance) {
  uint32_t deviceCount = 0;
  if (api.vkEnumeratePhysicalDevices(instance, &deviceCount, nullptr) != VK_SUCCESS ||
      deviceCount == 0) {
    return {};
  }
  std::vector<VkPhysicalDevice> devices(deviceCount);
  if (api.vkEnumeratePhysicalDevices(instance, &deviceCount, devices.data()) != VK_SUCCESS) {
    return {};
  }
  return devices;
}

/// Selects a graphics queue that can present to the embedder's actual surface. A candidate also
/// needs every extension and feature the logical device will request.
bool SelectPresentablePhysicalDevice(const VulkanApi& api, VkInstance instance,
                                     VkSurfaceKHR surface,
                                     std::span<const char* const> instanceExtensions,
                                     VkPhysicalDevice& selectedDevice,
                                     uint32_t& selectedQueueFamily) {
  if (surface == VK_NULL_HANDLE || api.vkGetPhysicalDeviceSurfaceSupportKHR == nullptr) {
    return false;
  }
  for (VkPhysicalDevice candidate : EnumeratePhysicalDevicesForSurface(api, instance)) {
    if (!CandidateMeetsAdapterRequirement(api, candidate) ||
        !CandidateHasPresentationFeatures(api, instanceExtensions, candidate)) {
      continue;
    }
    uint32_t queueFamily = 0;
    const CandidateQueueSupport result =
        ProbeCandidatePresentingQueue(api, candidate, surface, queueFamily);
    if (result == CandidateQueueSupport::TerminalFailure) {
      return false;
    }
    if (result == CandidateQueueSupport::Selected) {
      selectedDevice = candidate;
      selectedQueueFamily = queueFamily;
      return true;
    }
  }
  return false;
}

VkSurfaceKHR SurfaceFromHandle(uint64_t handle) {
  VkSurfaceKHR surface = VK_NULL_HANDLE;
  static_assert(sizeof(surface) == sizeof(handle));
  std::memcpy(&surface, &handle, sizeof(surface));
  return surface;
}

/// Whether \p physicalDevice enumerates \p extensionName.
/// @param api Resolved instance entry points. @param physicalDevice Device to query.
/// @param extensionName Extension to look for.
bool DeviceOffersExtension(const VulkanApi& api, VkPhysicalDevice physicalDevice,
                           const char* extensionName) {
  uint32_t extensionCount = 0;
  if (api.vkEnumerateDeviceExtensionProperties(physicalDevice, nullptr, &extensionCount, nullptr) !=
          VK_SUCCESS ||
      extensionCount == 0) {
    return false;
  }
  std::vector<VkExtensionProperties> extensions(extensionCount);
  if (api.vkEnumerateDeviceExtensionProperties(physicalDevice, nullptr, &extensionCount,
                                               extensions.data()) != VK_SUCCESS) {
    return false;
  }
  return std::ranges::any_of(extensions, [extensionName](const VkExtensionProperties& extension) {
    return std::strcmp(extension.extensionName, extensionName) == 0;
  });
}

bool ContainsExtension(std::span<const char* const> extensions, const char* name) {
  return std::ranges::any_of(extensions, [name](const char* extension) {
    return extension != nullptr && std::strcmp(extension, name) == 0;
  });
}

/// Selects a device maintenance alias whose complete instance dependencies are enabled.
const char* SelectMaintenanceExtension(const VulkanApi& api,
                                       std::span<const char* const> instanceExtensions,
                                       VkPhysicalDevice physicalDevice) {
  if (!ContainsExtension(instanceExtensions, VK_KHR_SURFACE_EXTENSION_NAME) ||
      !ContainsExtension(instanceExtensions, VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME) ||
      !DeviceOffersExtension(api, physicalDevice, VK_KHR_SWAPCHAIN_EXTENSION_NAME)) {
    return nullptr;
  }
  const char* maintenanceExtension = nullptr;
  if (ContainsExtension(instanceExtensions, VK_KHR_SURFACE_MAINTENANCE_1_EXTENSION_NAME) &&
      DeviceOffersExtension(api, physicalDevice, VK_KHR_SWAPCHAIN_MAINTENANCE_1_EXTENSION_NAME)) {
    maintenanceExtension = VK_KHR_SWAPCHAIN_MAINTENANCE_1_EXTENSION_NAME;
  } else if (ContainsExtension(instanceExtensions, VK_EXT_SURFACE_MAINTENANCE_1_EXTENSION_NAME) &&
             DeviceOffersExtension(api, physicalDevice,
                                   VK_EXT_SWAPCHAIN_MAINTENANCE_1_EXTENSION_NAME)) {
    maintenanceExtension = VK_EXT_SWAPCHAIN_MAINTENANCE_1_EXTENSION_NAME;
  }
  return maintenanceExtension;
}

bool HasPresentationDependencyClosure(std::span<const char* const> extensions) {
  return ContainsExtension(extensions, VK_KHR_SURFACE_EXTENSION_NAME) &&
         ContainsExtension(extensions, VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME) &&
         (ContainsExtension(extensions, VK_KHR_SURFACE_MAINTENANCE_1_EXTENSION_NAME) ||
          ContainsExtension(extensions, VK_EXT_SURFACE_MAINTENANCE_1_EXTENSION_NAME));
}

/// Collects the device extensions to enable and chains the feature structs they need.
///
/// Accumulates rather than assigns, so enabling a second extension or chaining a second features
/// struct cannot silently drop another one (or be dropped by it). Returns false when presentation
/// was asked for and this device cannot provide it, which is the one request here that can fail:
/// swapchain support has to be asked for before any surface exists to ask about, so a device
/// without it would otherwise refuse every surface later with nothing to point at.
///
/// @param api Resolved instance entry points.
/// @param instanceExtensions Enabled presentation instance extensions.
/// @param physicalDevice Device the extensions are checked against.
/// @param enableTimelineSemaphoreForTest Whether to request VK_KHR_timeline_semaphore.
/// @param enablePresentation Whether to request VK_KHR_swapchain.
/// @param deviceExtensions Extension names to enable; appended to.
/// @param timelineFeatures Feature struct chained when the timeline extension is requested; must
///   outlive the device creation call.
/// @param deviceInfo Creation info whose extension list and feature chain are filled in.
bool CollectDeviceExtensions(const VulkanApi& api, std::span<const char* const> instanceExtensions,
                             VkPhysicalDevice physicalDevice, bool enableTimelineSemaphoreForTest,
                             bool enablePresentation, std::vector<const char*>& deviceExtensions,
                             VkPhysicalDeviceTimelineSemaphoreFeaturesKHR& timelineFeatures,
                             VkPhysicalDeviceSwapchainMaintenance1FeaturesEXT& maintenanceFeatures,
                             VkDeviceCreateInfo& deviceInfo) {
  timelineFeatures.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES_KHR;
  timelineFeatures.timelineSemaphore = VK_TRUE;
  if (enableTimelineSemaphoreForTest) {
    deviceExtensions.push_back(VK_KHR_TIMELINE_SEMAPHORE_EXTENSION_NAME);
    timelineFeatures.pNext = const_cast<void*>(deviceInfo.pNext);
    deviceInfo.pNext = &timelineFeatures;
  }
  if (enablePresentation) {
    const char* maintenanceExtension =
        SelectMaintenanceExtension(api, instanceExtensions, physicalDevice);
    if (maintenanceExtension == nullptr) {
      return false;
    }
    deviceExtensions.push_back(VK_KHR_SWAPCHAIN_EXTENSION_NAME);
    deviceExtensions.push_back(maintenanceExtension);
    maintenanceFeatures.sType =
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SWAPCHAIN_MAINTENANCE_1_FEATURES_EXT;
    VkPhysicalDeviceFeatures2 queried = {};
    queried.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
    queried.pNext = &maintenanceFeatures;
    api.vkGetPhysicalDeviceFeatures2(physicalDevice, &queried);
    if (maintenanceFeatures.swapchainMaintenance1 != VK_TRUE) {
      return false;
    }
    maintenanceFeatures.pNext = const_cast<void*>(deviceInfo.pNext);
    deviceInfo.pNext = &maintenanceFeatures;
  }

  deviceInfo.enabledExtensionCount = static_cast<uint32_t>(deviceExtensions.size());
  deviceInfo.ppEnabledExtensionNames = deviceExtensions.empty() ? nullptr : deviceExtensions.data();
  return true;
}

/// Creates the logical device with the exact enabled extensions and feature chain.
VkDevice CreateLogicalDevice(const VulkanApi& api, VkPhysicalDevice selectedDevice,
                             uint32_t selectedQueueFamily,
                             std::span<const char* const> instanceExtensions,
                             bool enableTimelineSemaphoreForTest, bool enablePresentation,
                             bool& fullDrawIndexUint32) {
  // WebGPU semantics require bounds-checked buffer access; robustBufferAccess is the Vulkan
  // feature that provides it, and its support is mandatory (the specification's "Features"
  // chapter), so requiring it cannot lose devices. Fail closed anyway if a broken
  // implementation reports it unsupported.
  VkPhysicalDeviceFeatures supportedFeatures = {};
  api.vkGetPhysicalDeviceFeatures(selectedDevice, &supportedFeatures);
  if (supportedFeatures.robustBufferAccess != VK_TRUE) {
    return VK_NULL_HANDLE;
  }
  VkPhysicalDeviceFeatures enabledFeatures = {};
  enabledFeatures.robustBufferAccess = VK_TRUE;
  // Optional, so a device without it still creates; the runtime then refuses Uint32 index
  // buffers instead of letting 32-bit index values above the driver's cap read undefined data.
  fullDrawIndexUint32 = supportedFeatures.fullDrawIndexUint32 == VK_TRUE;
  enabledFeatures.fullDrawIndexUint32 = static_cast<VkBool32>(fullDrawIndexUint32);

  const float queuePriority = 1.0f;
  VkDeviceQueueCreateInfo queueInfo = {};
  queueInfo.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
  queueInfo.queueFamilyIndex = selectedQueueFamily;
  queueInfo.queueCount = 1;
  queueInfo.pQueuePriorities = &queuePriority;

  // Presentation adds swapchain maintenance with matching instance dependencies. Ordinary
  // headless devices retain the Vulkan 1.1 core feature set.
  VkDeviceCreateInfo deviceInfo = {};
  deviceInfo.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
  deviceInfo.queueCreateInfoCount = 1;
  deviceInfo.pQueueCreateInfos = &queueInfo;
  deviceInfo.pEnabledFeatures = &enabledFeatures;

  std::vector<const char*> deviceExtensions;
  VkPhysicalDeviceTimelineSemaphoreFeaturesKHR timelineFeatures = {};
  VkPhysicalDeviceSwapchainMaintenance1FeaturesEXT maintenanceFeatures = {};
  if (!CollectDeviceExtensions(api, instanceExtensions, selectedDevice,
                               enableTimelineSemaphoreForTest, enablePresentation, deviceExtensions,
                               timelineFeatures, maintenanceFeatures, deviceInfo)) {
    return VK_NULL_HANDLE;
  }

  VkDevice device = VK_NULL_HANDLE;
  if (api.vkCreateDevice(selectedDevice, &deviceInfo, nullptr, &device) != VK_SUCCESS) {
    return VK_NULL_HANDLE;
  }

  return device;
}

/// Resolves the device-level entry points, including the swapchain group when presentation was
/// enabled. @param loader Loader to resolve into. @param device Device to resolve against.
/// @param enablePresentation Whether the swapchain group is expected.
Status LoadDeviceEntryPoints(VulkanLoader& loader, VkDevice device, bool enablePresentation) {
  if (const Status status = loader.loadDevice(device); status.hasError()) {
    return status;
  }
  if (!enablePresentation) {
    return OkStatus();
  }
  return loader.loadPresentationDevice(device);
}

/// Best-effort: creates a debug-utils messenger that latches validation ERROR messages into the
/// device error state. On any failure the messenger stays null and validation output remains
/// log-only.
/// @param api Resolved instance entry points; the messenger functions are null when the
///   debug-utils extension was not enabled, and the messenger is then skipped.
/// @param instance Instance the messenger is created on.
/// @param userData Error state passed to the messenger callback.
DebugMessengerHandles CreateValidationMessenger(const VulkanApi& api, VkInstance instance,
                                                void* userData) {
  DebugMessengerHandles handles;
  handles.destroyFn = api.vkDestroyDebugUtilsMessengerEXT;
  if (api.vkCreateDebugUtilsMessengerEXT == nullptr || handles.destroyFn == nullptr) {
    return handles;
  }
  VkDebugUtilsMessengerCreateInfoEXT messengerInfo = {};
  messengerInfo.sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT;
  messengerInfo.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT;
  messengerInfo.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT;
  messengerInfo.pfnUserCallback = ValidationMessengerCallback;
  messengerInfo.pUserData = userData;
  if (api.vkCreateDebugUtilsMessengerEXT(instance, &messengerInfo, nullptr, &handles.messenger) !=
      VK_SUCCESS) {
    handles.messenger = VK_NULL_HANDLE;
  }
  return handles;
}

/// Sizes a descriptor pool to exactly the descriptor counts one bind group layout declares.
/// @param layoutDescriptor Layout the bind group is created against.
std::vector<VkDescriptorPoolSize> DescriptorPoolSizesFor(
    const BindGroupLayoutDescriptor& layoutDescriptor) {
  std::vector<VkDescriptorPoolSize> poolSizes;
  for (const BindGroupLayoutEntry& entry : layoutDescriptor.entries) {
    const VkDescriptorType type = ToVkDescriptorType(entry.type);
    bool found = false;
    for (VkDescriptorPoolSize& poolSize : poolSizes) {
      if (poolSize.type == type) {
        ++poolSize.descriptorCount;
        found = true;
        break;
      }
    }
    if (!found) {
      poolSizes.push_back(VkDescriptorPoolSize{type, 1});
    }
  }
  return poolSizes;
}

/// Looks up the descriptor type a layout declares for \p binding. Returns false when the layout
/// declares no such binding.
/// @param layoutDescriptor Layout the bind group is created against.
/// @param binding Binding number to look up.
/// @param outType Set to the declared descriptor type on success.
bool FindDescriptorTypeForBinding(const BindGroupLayoutDescriptor& layoutDescriptor,
                                  uint32_t binding, VkDescriptorType& outType) {
  for (const BindGroupLayoutEntry& layoutEntry : layoutDescriptor.entries) {
    if (layoutEntry.binding == binding) {
      outType = ToVkDescriptorType(layoutEntry.type);
      return true;
    }
  }
  return false;
}

/// Builds the color attachments of the compatibility render pass used for pipeline creation.
/// @param fragment Fragment stage declaring the color targets.
/// @param attachments Receives one attachment description per target.
/// @param colorRefs Receives one attachment reference per target.
void BuildCompatibilityAttachments(const FragmentState& fragment,
                                   std::vector<VkAttachmentDescription>& attachments,
                                   std::vector<VkAttachmentReference>& colorRefs) {
  for (size_t i = 0; i < fragment.targets.size(); ++i) {
    VkAttachmentDescription attachment = {};
    attachment.format = ToVkFormat(fragment.targets[i].format);
    attachment.samples = VK_SAMPLE_COUNT_1_BIT;
    attachment.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    attachment.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    attachment.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    attachment.initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    attachment.finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    attachments.push_back(attachment);
    colorRefs.push_back(
        VkAttachmentReference{static_cast<uint32_t>(i), VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL});
  }
}

/// Translates the vertex stage's buffer layouts: vertex buffer slot N maps directly to Vulkan
/// vertex input binding N.
/// @param vertex Vertex stage declaring the buffer layouts.
/// @param vertexBindings Receives one binding description per buffer layout.
/// @param vertexAttributes Receives one attribute description per attribute.
void BuildVertexInputDescriptions(
    const VertexState& vertex, std::vector<VkVertexInputBindingDescription>& vertexBindings,
    std::vector<VkVertexInputAttributeDescription>& vertexAttributes) {
  for (size_t bufferIndex = 0; bufferIndex < vertex.buffers.size(); ++bufferIndex) {
    const VertexBufferLayout& layoutDescriptor = vertex.buffers[bufferIndex];
    VkVertexInputBindingDescription binding = {};
    binding.binding = static_cast<uint32_t>(bufferIndex);
    binding.stride = layoutDescriptor.strideBytes;
    binding.inputRate = ToVkInputRate(layoutDescriptor.stepMode);
    vertexBindings.push_back(binding);
    for (const VertexAttribute& attribute : layoutDescriptor.attributes) {
      VkVertexInputAttributeDescription attributeDescription = {};
      attributeDescription.location = attribute.shaderLocation;
      attributeDescription.binding = static_cast<uint32_t>(bufferIndex);
      attributeDescription.format = ToVkVertexFormat(attribute.format);
      attributeDescription.offset = attribute.offsetBytes;
      vertexAttributes.push_back(attributeDescription);
    }
  }
}

/// Translates each color target's blend state into a Vulkan blend attachment.
/// @param fragment Fragment stage declaring the color targets.
std::vector<VkPipelineColorBlendAttachmentState> BuildBlendAttachments(
    const FragmentState& fragment) {
  std::vector<VkPipelineColorBlendAttachmentState> blendAttachments;
  for (const ColorTargetState& target : fragment.targets) {
    VkPipelineColorBlendAttachmentState blendAttachment = {};
    if (target.blend.has_value()) {
      blendAttachment.blendEnable = VK_TRUE;
      blendAttachment.srcColorBlendFactor = ToVkBlendFactor(target.blend->color.srcFactor);
      blendAttachment.dstColorBlendFactor = ToVkBlendFactor(target.blend->color.dstFactor);
      blendAttachment.colorBlendOp = ToVkBlendOp(target.blend->color.operation);
      blendAttachment.srcAlphaBlendFactor = ToVkBlendFactor(target.blend->alpha.srcFactor);
      blendAttachment.dstAlphaBlendFactor = ToVkBlendFactor(target.blend->alpha.dstFactor);
      blendAttachment.alphaBlendOp = ToVkBlendOp(target.blend->alpha.operation);
    } else {
      blendAttachment.blendEnable = VK_FALSE;
    }
    blendAttachment.colorWriteMask = ToVkColorWriteMask(target.writeMask);
    blendAttachments.push_back(blendAttachment);
  }
  return blendAttachments;
}

/// Returns the surface extensions presentation needs, or an empty list when the loader does not
/// offer the complete maintenance1 dependency closure. VK_EXT_headless_surface is optional and lets
/// the presentation contract be exercised on a machine with no display at all.
/// @param api Resolved global entry points.
std::vector<const char*> EnumeratePresentationExtensions(
    const VulkanApi& api, std::span<const char* const> requiredExtensions) {
  if (requiredExtensions.size() > std::numeric_limits<uint32_t>::max()) {
    return {};
  }
  std::vector<const char*> enabledExtensions;
  uint32_t extensionCount = 0;
  if (api.vkEnumerateInstanceExtensionProperties(nullptr, &extensionCount, nullptr) != VK_SUCCESS ||
      extensionCount == 0) {
    return enabledExtensions;
  }
  std::vector<VkExtensionProperties> extensions(extensionCount);
  if (api.vkEnumerateInstanceExtensionProperties(nullptr, &extensionCount, extensions.data()) !=
      VK_SUCCESS) {
    return enabledExtensions;
  }

  std::vector<const char*> offeredExtensions;
  offeredExtensions.reserve(extensions.size());
  for (const VkExtensionProperties& extension : extensions) {
    offeredExtensions.push_back(extension.extensionName);
  }
  return SelectPresentationExtensionsForTest(offeredExtensions, requiredExtensions);
}

/// Creates an instance with the complete requested presentation dependency closure.
VkInstance CreateNativeInstance(const VulkanApi& api, bool withPresentation,
                                std::span<const char* const> requiredExtensions,
                                bool& debugUtilsEnabled,
                                std::vector<const char*>& presentationExtensions) {
  // Vulkan 1.1 requires instance-level 1.1 support. On a 1.0-only loader
  // vkEnumerateInstanceVersion still exists as a loader export in loaders new enough for this
  // backend's deployment targets; a version below 1.1 fails closed here.
  uint32_t instanceVersion = 0;
  if (api.vkEnumerateInstanceVersion(&instanceVersion) != VK_SUCCESS ||
      instanceVersion < kTargetApiVersion) {
    return VK_NULL_HANDLE;
  }

  // Enable the Khronos validation layer only when the loader enumerates it, and the debug-utils
  // messenger extension only alongside it: the messenger turns validation ERROR messages into
  // latched device errors (see ValidationMessengerCallback) instead of log lines.
  const std::vector<const char*> enabledLayers = EnumerateValidationLayer(api);
  std::vector<const char*> enabledExtensions =
      EnumerateDebugUtilsExtension(api, !enabledLayers.empty());
  debugUtilsEnabled = !enabledExtensions.empty();

  // Presentation is opt in, so the default instance stays exactly as headless as it was.
  if (withPresentation) {
    presentationExtensions = EnumeratePresentationExtensions(api, requiredExtensions);
    if (presentationExtensions.empty()) {
      return VK_NULL_HANDLE;
    }
    enabledExtensions.insert(enabledExtensions.end(), presentationExtensions.begin(),
                             presentationExtensions.end());
  }

  VkApplicationInfo applicationInfo = {};
  applicationInfo.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
  applicationInfo.pApplicationName = "donner";
  applicationInfo.applicationVersion = 1;
  applicationInfo.pEngineName = "donner-gpu";
  applicationInfo.engineVersion = 1;
  applicationInfo.apiVersion = kTargetApiVersion;

  VkInstanceCreateInfo instanceInfo = {};
  instanceInfo.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
  instanceInfo.pApplicationInfo = &applicationInfo;
  instanceInfo.enabledLayerCount = static_cast<uint32_t>(enabledLayers.size());
  instanceInfo.ppEnabledLayerNames = enabledLayers.empty() ? nullptr : enabledLayers.data();
  // Headless: no surface extensions; debug utils only (see above).
  instanceInfo.enabledExtensionCount = static_cast<uint32_t>(enabledExtensions.size());
  instanceInfo.ppEnabledExtensionNames =
      enabledExtensions.empty() ? nullptr : enabledExtensions.data();

  VkInstance instance = VK_NULL_HANDLE;
  if (api.vkCreateInstance(&instanceInfo, nullptr, &instance) != VK_SUCCESS) {
    return VK_NULL_HANDLE;
  }

  return instance;
}

/// Opens the Vulkan loader, checks that it offers the API version this backend targets, and
/// creates the instance with the validation layer and debug-utils messenger extension when they
/// are available, plus the surface extensions when presentation was asked for.
/// @param withPresentation Whether to enable the surface extensions as well.
InstanceSetup CreateInstance(bool withPresentation,
                             std::span<const char* const> requiredExtensions) {
  InstanceSetup setup;
  // Vulkan is reached entirely through the loader this opens: nothing in this backend is a
  // link-time symbol, so a machine without a Vulkan runtime reports it here instead of failing
  // to start.
  Result<std::shared_ptr<VulkanLoader>> loaderResult = VulkanLoader::Open();
  if (loaderResult.hasError()) {
    std::fprintf(stderr, "[donner::gpu::vulkan] %s\n", loaderResult.error().message.c_str());
    return {};
  }
  const std::shared_ptr<VulkanLoader> loader = std::move(loaderResult).result();
  const VulkanApi& api = loader->api();

  bool debugUtilsEnabled = false;
  std::vector<const char*> presentationExtensions;
  const VkInstance instance = CreateNativeInstance(api, withPresentation, requiredExtensions,
                                                   debugUtilsEnabled, presentationExtensions);
  if (instance == VK_NULL_HANDLE) {
    return {};
  }

  // Instance-level entry points exist only once an instance does. Nothing below may be called
  // before this succeeds; on failure the instance is unreachable except through the one entry
  // point that destroys it, so release it only when that one resolved.
  if (const Status status = loader->loadInstance(instance, debugUtilsEnabled); status.hasError()) {
    std::fprintf(stderr, "[donner::gpu::vulkan] %s\n", status.error().message.c_str());
    if (api.vkDestroyInstance != nullptr) {
      api.vkDestroyInstance(instance, nullptr);
    }
    return {};
  }

  if (!presentationExtensions.empty()) {
    const bool headlessSurfaceEnabled =
        std::ranges::any_of(presentationExtensions, [](const char* name) {
          return std::strcmp(name, VK_EXT_HEADLESS_SURFACE_EXTENSION_NAME) == 0;
        });
    if (const Status status = loader->loadPresentationInstance(instance, headlessSurfaceEnabled);
        status.hasError()) {
      std::fprintf(stderr, "[donner::gpu::vulkan] %s\n", status.error().message.c_str());
      api.vkDestroyInstance(instance, nullptr);
      return {};
    }
    setup.headlessSurfaceAvailable = headlessSurfaceEnabled;
    setup.presentationExtensions = std::move(presentationExtensions);
  }

  setup.loader = loader;
  setup.instance = instance;
  setup.debugMessengerAvailable = debugUtilsEnabled;
  return setup;
}

}  // namespace internal

std::vector<const char*> SelectPresentationExtensionsForTest(
    std::span<const char* const> offeredExtensions,
    std::span<const char* const> requiredExtensions) {
  const auto offers = [offeredExtensions](const char* name) {
    return internal::ContainsExtension(offeredExtensions, name);
  };
  if (!internal::HasPresentationDependencyClosure(offeredExtensions)) {
    return {};
  }
  std::vector<const char*> enabledExtensions = {VK_KHR_SURFACE_EXTENSION_NAME,
                                                VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME};
  for (const char* name :
       {VK_KHR_SURFACE_MAINTENANCE_1_EXTENSION_NAME, VK_EXT_SURFACE_MAINTENANCE_1_EXTENSION_NAME}) {
    if (offers(name)) {
      enabledExtensions.push_back(name);
    }
  }
  if (offers(VK_EXT_HEADLESS_SURFACE_EXTENSION_NAME)) {
    enabledExtensions.push_back(VK_EXT_HEADLESS_SURFACE_EXTENSION_NAME);
  }
  for (const char* required : requiredExtensions) {
    if (required == nullptr || !offers(required)) {
      return {};
    }
    if (std::ranges::none_of(enabledExtensions, [required](const char* enabled) {
          return std::strcmp(enabled, required) == 0;
        })) {
      enabledExtensions.push_back(required);
    }
  }
  return enabledExtensions;
}

VulkanPresentationProbe::VulkanPresentationProbe(std::unique_ptr<Impl> impl)
    : impl_(std::move(impl)) {}
VulkanPresentationProbe::~VulkanPresentationProbe() = default;
void* VulkanPresentationProbe::nativeInstance() const {
  return impl_ != nullptr ? impl_->setup.instance : nullptr;
}

void VulkanPresentationProbe::destroyExternalSurface(uint64_t surfaceHandle) {
  if (impl_ != nullptr && impl_->setup.instance != VK_NULL_HANDLE && surfaceHandle != 0) {
    impl_->setup.loader->api().vkDestroySurfaceKHR(
        impl_->setup.instance, internal::SurfaceFromHandle(surfaceHandle), nullptr);
  }
}

bool VulkanSurfaceRetirement::accept() {
  VulkanSurfaceRetirementState expected = VulkanSurfaceRetirementState::Unattached;
  return state_.compare_exchange_strong(expected, VulkanSurfaceRetirementState::Live,
                                        std::memory_order_acq_rel);
}

void VulkanSurfaceRetirement::retire() {
  VulkanSurfaceRetirementState expected = VulkanSurfaceRetirementState::Live;
  (void)state_.compare_exchange_strong(expected, VulkanSurfaceRetirementState::Retired,
                                       std::memory_order_release);
}

void VulkanSurfaceRetirement::markUnproven() {
  VulkanSurfaceRetirementState expected = VulkanSurfaceRetirementState::Live;
  (void)state_.compare_exchange_strong(expected, VulkanSurfaceRetirementState::Unproven,
                                       std::memory_order_release);
}

bool VulkanSurfaceRetirement::claimPlatformRelease() {
  VulkanSurfaceRetirementState current = state_.load(std::memory_order_acquire);
  while (current == VulkanSurfaceRetirementState::Unattached ||
         current == VulkanSurfaceRetirementState::Retired) {
    if (state_.compare_exchange_weak(current, VulkanSurfaceRetirementState::Released,
                                     std::memory_order_acq_rel, std::memory_order_acquire)) {
      return true;
    }
  }
  return false;
}

VulkanSharedRoot::VulkanSharedRoot(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
VulkanSharedRoot::~VulkanSharedRoot() = default;
uint32_t VulkanSharedRoot::maxTextureDimension2D() const {
  return impl_->maxTextureDimension2D;
}

const std::shared_ptr<DeviceLostState>& VulkanSharedRoot::lostState() const {
  return impl_->lostState;
}

std::shared_ptr<VulkanSurfaceRetirement> VulkanSharedRoot::registerExternalSurface(
    uint64_t surfaceHandle) {
  if (surfaceHandle == 0 || impl_ == nullptr || !impl_->presentationEnabled) {
    return nullptr;
  }
  const std::lock_guard lock(impl_->externalSurfaceMutex);
  if (impl_->externalSurfaces.contains(surfaceHandle)) {
    return nullptr;
  }
  std::shared_ptr<VulkanSurfaceRetirement> retirement(new VulkanSurfaceRetirement());
  impl_->externalSurfaces.emplace(surfaceHandle, retirement);
  return retirement;
}

std::shared_ptr<VulkanSurfaceRetirement> VulkanSharedRoot::findExternalSurface(
    uint64_t surfaceHandle) const {
  const std::lock_guard lock(impl_->externalSurfaceMutex);
  const auto found = impl_->externalSurfaces.find(surfaceHandle);
  return found == impl_->externalSurfaces.end() ? nullptr : found->second;
}

bool VulkanSharedRoot::destroyExternalSurface(
    uint64_t surfaceHandle, const std::shared_ptr<VulkanSurfaceRetirement>& retirement) {
  if (retirement == nullptr || findExternalSurface(surfaceHandle) != retirement) {
    return false;
  }
  if (!retirement->claimPlatformRelease()) {
    return false;
  }
  impl_->api->vkDestroySurfaceKHR(impl_->instance, internal::SurfaceFromHandle(surfaceHandle),
                                    nullptr);
  return true;
}

std::optional<TextureFormat> VulkanSharedRoot::preferredExternalSurfaceFormat(
    uint64_t surfaceHandle) const {
  if (surfaceHandle == 0 || impl_ == nullptr || !impl_->presentationEnabled) {
    return std::nullopt;
  }
  const VkSurfaceKHR surface = internal::SurfaceFromHandle(surfaceHandle);
  uint32_t count = 0;
  if (impl_->api->vkGetPhysicalDeviceSurfaceFormatsKHR(impl_->physicalDevice, surface, &count,
                                                       nullptr) != VK_SUCCESS ||
      count == 0) {
    return std::nullopt;
  }
  std::vector<VkSurfaceFormatKHR> formats(count);
  if (impl_->api->vkGetPhysicalDeviceSurfaceFormatsKHR(impl_->physicalDevice, surface, &count,
                                                       formats.data()) != VK_SUCCESS) {
    return std::nullopt;
  }
  const std::vector<TextureFormat> runtimeFormats = RuntimeSurfaceFormatsForTest(formats);
  for (TextureFormat preferred : {TextureFormat::BGRA8Unorm, TextureFormat::RGBA8Unorm}) {
    if (std::ranges::find(runtimeFormats, preferred) != runtimeFormats.end()) {
      return preferred;
    }
  }
  return std::nullopt;
}

void* VulkanSharedRoot::nativeInstance() const {
  return impl_->presentationEnabled ? impl_->instance : nullptr;
}

bool VulkanSharedRoot::executionLockedForTest() const {
  if (impl_->executionMutex.try_lock()) {
    impl_->executionMutex.unlock();
    return false;
  }
  return true;
}

}  // namespace donner::gpu::vulkan
