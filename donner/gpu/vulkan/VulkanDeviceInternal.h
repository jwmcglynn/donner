#pragma once
/// @file
/// Internal implementation structs and helpers shared across the VulkanDevice translation units.

#include <vulkan/vulkan.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <format>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "donner/base/Utils.h"
#include "donner/gpu/BufferMappingTable.h"
#include "donner/gpu/DeviceLost.h"
#include "donner/gpu/GpuLimits.h"
#include "donner/gpu/vulkan/VulkanBufferAllocator.h"
#include "donner/gpu/vulkan/VulkanDevice.h"
#include "donner/gpu/vulkan/VulkanLoader.h"
#include "donner/gpu/vulkan/VulkanQueueProgress.h"
#include "donner/gpu/vulkan/VulkanResourceState.h"
#include "donner/gpu/vulkan/VulkanSwapchain.h"

/// Holds the device's \ref details::ExclusiveUseCheck for the rest of the enclosing entry point.
#define DONNER_VULKAN_DEVICE_ENTRY()                          \
  const details::ExclusiveUseCheck::Scope exclusiveUseScope = \
      enterExclusiveUse("VulkanDevice", __func__)

namespace donner::gpu::vulkan {

/// @cond INTERNAL
namespace internal {

/// Vulkan API version this backend targets (see the class comment: 1.1 core only).
inline constexpr uint32_t kTargetApiVersion = VK_API_VERSION_1_1;

/// Stable family tag for runtime devices that can alias images over one Vulkan root.
inline constexpr char kVulkanTextureShareFamily = 0;

/// How long the synchronous internal texture-upload submission waits while the queue it is on
/// makes no progress (60 s). A stuck driver fails closed with an error instead of hanging the
/// caller forever, while an upload behind a long backlog that is still progressing completes.
inline constexpr std::chrono::seconds kUploadStallTimeout{60};

/// How long a host access waits on the buffer's outstanding submission while the queue it is on
/// makes no progress.
inline constexpr std::chrono::milliseconds kBusyBufferAccessStallTimeout{5000};

/// How long device destruction waits for each outstanding fence while the queue it is on makes
/// no progress, before it gives up proving the work complete.
inline constexpr std::chrono::milliseconds kTeardownStallTimeout{5000};

/// Only these submission errors guarantee that resources and synchronization are unchanged.
bool SubmissionWasRejected(VkResult result);

/// Device loss from a completion operation has the same completion guarantee as success.
bool CompletionWasProven(VkResult result);

/// Builds a fail-closed \ref GpuError for a failed Vulkan call.
GpuError VkError(std::string_view what, VkResult result);

std::string DescribeMarker(const std::optional<VulkanQueueProgressMarker>& marker);
std::string DescribeQueueProgress(const VulkanQueueProgressSnapshot& progress);

/// Ensures \p table covers \p slotIndex and stores \p value there. Slots are value-initialized
/// (empty optionals) until written.
template <typename T>
void SetSlot(std::vector<T>& table, uint32_t slotIndex, T value) {
  if (table.size() <= slotIndex) {
    table.resize(slotIndex + 1);
  }
  table[slotIndex] = std::move(value);
}

/// Returns a pointer to the record stored at \p slotIndex, or nullptr if the slot is empty.
template <typename Record>
Record* FindRecord(std::vector<std::optional<Record>>& table, uint32_t slotIndex) {
  if (slotIndex >= table.size() || !table[slotIndex].has_value()) {
    return nullptr;
  }
  return &table[slotIndex].value();
}

VkFormat ToVkFormat(TextureFormat format);
VkFilter ToVkFilter(FilterMode mode);
VkSamplerAddressMode ToVkAddressMode(AddressMode mode);
VkFormat ToVkVertexFormat(VertexFormat format);
VkVertexInputRate ToVkInputRate(VertexStepMode mode);
VkPrimitiveTopology ToVkTopology(PrimitiveTopology topology);
VkCullModeFlags ToVkCullMode(CullMode mode);
VkBlendFactor ToVkBlendFactor(BlendFactor factor);
VkBlendOp ToVkBlendOp(BlendOperation operation);
VkColorComponentFlags ToVkColorWriteMask(ColorWriteMask mask);
VkAttachmentLoadOp ToVkLoadOp(LoadOp op);
VkAttachmentStoreOp ToVkStoreOp(StoreOp op);
VkDescriptorType ToVkDescriptorType(BindingType type);
VkShaderStageFlags ToVkShaderStages(ShaderStage visibility);
VkBufferUsageFlags ToVkBufferUsage(BufferUsage usage);
VkImageUsageFlags ToVkImageUsage(TextureUsage usage);

std::optional<uint32_t> FindMemoryType(const VkPhysicalDeviceMemoryProperties& properties,
                                       uint32_t typeBits, VkMemoryPropertyFlags required);
VkImageSubresourceRange FullColorRange();

/// Latched first-failure state shared with the debug-utils messenger callback. Vulkan may
/// invoke the callback from any thread, so the flag is atomic and the message is mutex-guarded;
/// the owning device reads it from its single owning thread.
struct ErrorState {
  std::atomic<bool> hadError{false};  //!< True once any failure was recorded.
  std::mutex mutex;                   //!< Guards \ref message.
  std::string message;                //!< First recorded failure message.

  /// Latches \p newMessage (first failure wins). @param newMessage Failure description.
  void record(std::string newMessage) {
    hadError.store(true, std::memory_order_release);
    const std::lock_guard<std::mutex> lock(mutex);
    if (message.empty()) {
      message = std::move(newMessage);
    }
  }

  /// Returns the first recorded failure message (empty if none).
  std::string firstMessage() {
    const std::lock_guard<std::mutex> lock(mutex);
    return message;
  }
};

void RecordImageBarrier(const VulkanApi& api, VkCommandBuffer commandBuffer, VkImage image,
                        const ImageBarrierParams& params);

bool SelectGraphicsPhysicalDevice(const VulkanApi& api, VkInstance instance,
                                  VkPhysicalDevice& selectedDevice, uint32_t& selectedQueueFamily);
bool SelectPresentablePhysicalDevice(const VulkanApi& api, VkInstance instance,
                                     VkSurfaceKHR surface,
                                     std::span<const char* const> instanceExtensions,
                                     VkPhysicalDevice& selectedDevice,
                                     uint32_t& selectedQueueFamily);
VkSurfaceKHR SurfaceFromHandle(uint64_t handle);
VkDevice CreateLogicalDevice(const VulkanApi& api, VkPhysicalDevice selectedDevice,
                             uint32_t selectedQueueFamily,
                             std::span<const char* const> instanceExtensions,
                             bool enableTimelineSemaphoreForTest, bool enablePresentation,
                             bool& fullDrawIndexUint32);
Status LoadDeviceEntryPoints(VulkanLoader& loader, VkDevice device, bool enablePresentation);

/// A debug-utils messenger plus the entry point that destroys it.
struct DebugMessengerHandles {
  VkDebugUtilsMessengerEXT messenger = VK_NULL_HANDLE;      //!< Created messenger, or null.
  PFN_vkDestroyDebugUtilsMessengerEXT destroyFn = nullptr;  //!< Destroy entry point, or null.
};

DebugMessengerHandles CreateValidationMessenger(const VulkanApi& api, VkInstance instance,
                                                void* userData);

std::vector<VkDescriptorPoolSize> DescriptorPoolSizesFor(
    const BindGroupLayoutDescriptor& layoutDescriptor);
bool FindDescriptorTypeForBinding(const BindGroupLayoutDescriptor& layoutDescriptor,
                                  uint32_t binding, VkDescriptorType& outType);
void BuildCompatibilityAttachments(const FragmentState& fragment,
                                   std::vector<VkAttachmentDescription>& attachments,
                                   std::vector<VkAttachmentReference>& colorRefs);
void BuildVertexInputDescriptions(const VertexState& vertex,
                                  std::vector<VkVertexInputBindingDescription>& vertexBindings,
                                  std::vector<VkVertexInputAttributeDescription>& vertexAttributes);
std::vector<VkPipelineColorBlendAttachmentState> BuildBlendAttachments(
    const FragmentState& fragment);

/// Destroys \p handle through \p destroyFn when it is set, then clears it.
/// @param device Owning logical device.
/// @param handle Vulkan handle to destroy.
/// @param destroyFn Vulkan destroy entry point for the handle type.
template <typename Handle, typename DestroyFn>
void DestroyIfSet(VkDevice device, Handle& handle, DestroyFn destroyFn) {
  if (handle != VK_NULL_HANDLE) {
    destroyFn(device, handle, nullptr);
    handle = VK_NULL_HANDLE;
  }
}

/// The Vulkan instance a device is built on, together with the loader that resolved it.
///
/// An empty setup (null loader) means instance creation failed; the reason has already been
/// reported.
struct InstanceSetup {
  std::shared_ptr<VulkanLoader> loader;  //!< Loader kept open for the instance's lifetime.
  VkInstance instance = VK_NULL_HANDLE;  //!< Created instance, or null on failure.
  bool debugMessengerAvailable = false;  //!< True when debug-utils was enabled on it.
  std::vector<const char*> presentationExtensions;  //!< Enabled surface extension closure.
  bool headlessSurfaceAvailable = false;  //!< True when headless surfaces were enabled with them.
};

VkInstance CreateNativeInstance(const VulkanApi& api, bool withPresentation,
                                std::span<const char* const> requiredExtensions,
                                bool& debugUtilsEnabled,
                                std::vector<const char*>& presentationExtensions);
InstanceSetup CreateInstance(bool withPresentation = false,
                             std::span<const char* const> requiredExtensions = {});

/// Owns a native image until every producer, registration, token and in-flight use releases it.
/// The retained root keeps the VkDevice, its entry points and the loader alive on any thread.
struct VulkanImageAllocation {
  VulkanImageAllocation(std::shared_ptr<VulkanSharedRoot> rootIn, const VulkanApi* apiIn,
                        VkDevice deviceIn, VkImage imageIn, VkDeviceMemory memoryIn)
      : root(std::move(rootIn)), api(apiIn), device(deviceIn), image(imageIn), memory(memoryIn) {}

  VulkanImageAllocation(const VulkanImageAllocation&) = delete;
  VulkanImageAllocation& operator=(const VulkanImageAllocation&) = delete;

  ~VulkanImageAllocation() {
    api->vkDestroyImage(device, image, nullptr);
    api->vkFreeMemory(device, memory, nullptr);
  }

  std::shared_ptr<VulkanSharedRoot> root;
  const VulkanApi* api;
  VkDevice device;
  VkImage image;
  VkDeviceMemory memory;
};

}  // namespace internal

/// One physical Vulkan owner shared by independently validated runtime devices.
struct VulkanSharedRoot::Impl {
  std::shared_ptr<VulkanLoader> loader;  //!< Keeps every native entry point callable.
  const VulkanApi* api = nullptr;        //!< Entry points owned by \ref loader.
  VkInstance instance = VK_NULL_HANDLE;
  VkPhysicalDevice physicalDevice = VK_NULL_HANDLE;
  VkDevice device = VK_NULL_HANDLE;
  VkQueue queue = VK_NULL_HANDLE;
  uint32_t queueFamilyIndex = 0;
  VkPhysicalDeviceMemoryProperties memoryProperties = {};
  uint32_t maxTextureDimension2D = 0;
  bool fullDrawIndexUint32 = false;
  bool debugMessengerAvailable = false;
  bool presentationEnabled = false;
  bool headlessSurfaceEnabled = false;
  std::shared_ptr<DeviceLostState> lostState;
  std::mutex executionMutex;  //!< Serializes image barrier recording through state commit.
  std::mutex queueMutex;      //!< Vulkan requires external synchronization of one VkQueue.
  std::mutex externalSurfaceMutex;
  std::map<uint64_t, std::shared_ptr<VulkanSurfaceRetirement>> externalSurfaces;
  /// Progress of the queue every runtime device over this root submits to. Created with the first
  /// runtime device, and destroyed before the device its events belong to.
  std::unique_ptr<VulkanQueueProgress> queueProgress;

  ~Impl() {
    queueProgress.reset();
    if (api == nullptr) {
      return;
    }
    if (device != VK_NULL_HANDLE && api->vkDestroyDevice != nullptr) {
      api->vkDestroyDevice(device, nullptr);
    }
    if (instance != VK_NULL_HANDLE && api->vkDestroyInstance != nullptr) {
      api->vkDestroyInstance(instance, nullptr);
    }
  }
};

struct VulkanPresentationProbe::Impl {
  internal::InstanceSetup setup;
  std::vector<std::string> requiredExtensions;
  std::shared_ptr<DeviceLostState> lostState;

  ~Impl() {
    if (setup.instance != VK_NULL_HANDLE && setup.loader != nullptr) {
      setup.loader->api().vkDestroyInstance(setup.instance, nullptr);
    }
  }
};

/// Vulkan state of a VulkanDevice: instance/device/queue handles plus per-resource slot tables
/// mirroring the validated slot indices handed to the `on*` hooks.
struct VulkanDevice::Impl {
  /// Lives until process exit so neither the gate nor a quarantined loader is destructed.
  struct AdmissionGate {
    std::mutex mutex;
    bool closed = false;
    Impl* retained = nullptr;
  };

  static AdmissionGate& admissionGate() {
    static AdmissionGate* const gate = new AdmissionGate;
    return *gate;
  }

  Impl* retainedNext = nullptr;      //!< Intrusive quarantine link; insertion cannot allocate.
  bool executionUncertain = false;   //!< Failed submission may still reference every resource.
  std::optional<VulkanApi> testApi;  //!< Owns fake entry points when no loader exists.
  std::shared_ptr<VulkanSurfaceLifetime> surfaceLifetime =
      std::make_shared<VulkanSurfaceLifetime>();  //!< Preallocated child lifetime signal.

  /// Preserves the complete native ownership graph while the caller holds the admission lock.
  static void quarantineUnderAdmissionLock(std::unique_ptr<Impl> impl, AdmissionGate& gate) {
    gate.closed = true;
    impl->retainedNext = gate.retained;
    gate.retained = impl.release();
  }

  /// Keeps the native device and queue alive while this runtime device owns work over them.
  std::shared_ptr<VulkanSharedRoot> nativeRoot;
  std::mutex* executionMutex = nullptr;  //!< Shared image-state order, null for fake test owners.
  std::mutex* queueMutex = nullptr;  //!< Shared queue call lock, null only for fake test owners.
  /// Progress of the shared queue, owned by \ref nativeRoot; null for fake test owners without
  /// event entry points, whose command buffers then set no events and whose waits bound their
  /// whole duration.
  VulkanQueueProgress* queueProgress = nullptr;
  /// Queue progress owned directly by a fake teardown-test device when its fake API exposes event
  /// entry points; destroyed before \ref device.
  std::unique_ptr<VulkanQueueProgress> ownedTestQueueProgress;
  /// Stall bound used by teardown fence waits; overridable in deterministic teardown tests.
  std::chrono::milliseconds teardownStallTimeout = internal::kTeardownStallTimeout;

  /// Holds image-state order through command encoding, native submit and commit or rollback.
  /// The native queue lock is taken only inside this lock, never the reverse.
  [[nodiscard]] std::unique_lock<std::mutex> lockExecution() const {
    return executionMutex != nullptr ? std::unique_lock<std::mutex>(*executionMutex)
                                     : std::unique_lock<std::mutex>();
  }

  /// Keeps the Vulkan loader library open. Every entry point this device calls is code inside
  /// that library, so it must outlive every Vulkan object below.
  std::shared_ptr<VulkanLoader> loader;
  /// Entry points resolved for this instance and device; owned by \ref loader.
  const VulkanApi* api = nullptr;

  VkInstance instance = VK_NULL_HANDLE;                    //!< Owning instance; set by Create.
  VkPhysicalDevice physicalDevice = VK_NULL_HANDLE;        //!< Selected physical device.
  VkPhysicalDeviceMemoryProperties memoryProperties = {};  //!< Memory heaps/types of the device.
  /// Where buffer memory comes from. One dedicated allocation per buffer today; the seam exists
  /// so a suballocating implementation can replace that without touching any call site.
  std::unique_ptr<BufferSuballocator> bufferAllocator;
  VkDevice device = VK_NULL_HANDLE;            //!< Logical device.
  VkQueue queue = VK_NULL_HANDLE;              //!< The single graphics queue.
  uint32_t queueFamilyIndex = 0;               //!< Family index of \ref queue.
  VkCommandPool commandPool = VK_NULL_HANDLE;  //!< Pool for all command buffers.
  bool fullDrawIndexUint32 = false;            //!< Whether the full Uint32 index range is enabled.

  /// A buffer plus the memory it was bound into, persistently mapped (host-visible + coherent;
  /// see the class comment for why every buffer is host-visible). Where that memory comes from
  /// is the allocator's decision, not this record's.
  struct BufferRecord {
    VkBuffer buffer = VK_NULL_HANDLE;  //!< Buffer handle.
    BufferAllocation allocation;       //!< Memory this buffer was bound into.
    VkDeviceSize byteSize = 0;         //!< Creation size in bytes.
    uint64_t uploadSerial = 0;  //!< Last submission containing a queued write to this buffer.
  };

  /// An image plus its dedicated allocation. Its synchronization state lives in \ref syncStates
  /// rather than here, because that state is staged during an encode and committed only once the
  /// submission reached the queue. Tracking at encode time is valid because submissions execute
  /// in order on the single queue.
  struct TextureRecord {
    VkImage image = VK_NULL_HANDLE;          //!< Image handle.
    VkDeviceMemory memory = VK_NULL_HANDLE;  //!< Dedicated allocation.
    std::shared_ptr<internal::VulkanImageAllocation>
        allocation;                                    //!< Keeps an exported image alive.
    TextureFormat format = TextureFormat::RGBA8Unorm;  //!< RHI format (for copy texel math).
    Extent2d size;                                     //!< Extent in texels.
    TextureUsage usage = TextureUsage::None;           //!< RHI usage flags.
    /// False for a frame acquired from a surface: the swapchain owns those images and destroys
    /// them with itself, so destroying one here would destroy an image this device never made.
    bool ownsImage = true;
    bool registered = false;  //!< This runtime device did not allocate the image.
  };

  struct ExportedImage final : ExportedTextureBacking {
    ExportedImage(TextureRecord recordIn, TextureSyncStateTable::SharedStateHandle stateIn)
        : record(std::move(recordIn)), state(std::move(stateIn)) {}

    TextureRecord record;
    TextureSyncStateTable::SharedStateHandle state;
  };

  /// A view of a texture slot; the VkImageView is created once at view creation.
  struct TextureViewRecord {
    VkImageView view = VK_NULL_HANDLE;  //!< View handle.
    uint32_t textureSlot = 0;           //!< Slot of the viewed texture.
  };

  /// A descriptor set layout plus the validated descriptor it was created from (snapshotted so
  /// bind-group creation never depends on later slot state).
  struct BindGroupLayoutRecord {
    VkDescriptorSetLayout layout = VK_NULL_HANDLE;  //!< Set layout handle.
    BindGroupLayoutDescriptor descriptor;           //!< Validated creation descriptor.
  };

  /// A descriptor set plus its dedicated one-set pool (destroying the pool frees the set) and
  /// the texture slots its sampled-texture entries reference (snapshotted at creation), so
  /// encode can pre-transition sampled textures to the layout the descriptor writes declare.
  struct BindGroupRecord {
    VkDescriptorPool pool = VK_NULL_HANDLE;     //!< Dedicated descriptor pool.
    VkDescriptorSet set = VK_NULL_HANDLE;       //!< The allocated descriptor set.
    std::vector<uint32_t> sampledTextureSlots;  //!< Texture slots of sampled-texture entries.
    std::vector<uint32_t> storageTextureSlots;  //!< Texture slots of storage-texture entries.
  };

  /// Shared ownership wrapper for a VkPipelineLayout. Pipelines retain the wrapper so
  /// vkCmdBindDescriptorSets at encode time stays valid even after the RHI PipelineLayout
  /// resource (exempt from submission pinning) is destroyed - the "snapshot or retain"
  /// requirement in Device.h.
  struct PipelineLayoutHandle {
    /// Entry points used to destroy \ref layout. Held here because this outlives the slot it was
    /// created for: a pipeline retains its layout, so the destructor can run after the owning
    /// slot is gone.
    const VulkanApi* api = nullptr;
    VkDevice device = VK_NULL_HANDLE;          //!< Device that owns \ref layout.
    VkPipelineLayout layout = VK_NULL_HANDLE;  //!< Pipeline layout handle.
    uint32_t descriptorSetCount = 0;           //!< Number of descriptor sets in the layout.

    /// Destructor; destroys the pipeline layout.
    ~PipelineLayoutHandle() {
      if (layout != VK_NULL_HANDLE && api != nullptr) {
        api->vkDestroyPipelineLayout(device, layout, nullptr);
      }
    }
  };

  /// A compiled graphics pipeline, its compatibility render pass (used only for pipeline
  /// creation; per-submission passes are compatible by format/sample-count), and the retained
  /// pipeline layout.
  struct RenderPipelineRecord {
    VkPipeline pipeline = VK_NULL_HANDLE;            //!< Compiled pipeline.
    VkRenderPass compatRenderPass = VK_NULL_HANDLE;  //!< Pipeline-creation render pass.
    std::shared_ptr<PipelineLayoutHandle> layout;    //!< Retained pipeline layout.
  };

  std::vector<std::optional<BufferRecord>> buffers;                    //!< Buffer slots.
  std::vector<std::optional<TextureRecord>> textures;                  //!< Texture slots.
  std::vector<std::optional<TextureViewRecord>> textureViews;          //!< View slots.
  std::vector<VkSampler> samplers;                                     //!< Sampler slots.
  std::vector<std::optional<BindGroupLayoutRecord>> bindGroupLayouts;  //!< Layout slots.
  std::vector<std::optional<BindGroupRecord>> bindGroups;              //!< Bind group slots.
  std::vector<std::shared_ptr<PipelineLayoutHandle>> pipelineLayouts;  //!< Pipeline layouts.
  std::vector<VkShaderModule> shaderModules;                           //!< Shader module slots.
  /// A compiled compute pipeline plus the retained pipeline layout its descriptor binds need.
  struct ComputePipelineRecord {
    VkPipeline pipeline = VK_NULL_HANDLE;          //!< Compiled pipeline.
    std::shared_ptr<PipelineLayoutHandle> layout;  //!< Retained pipeline layout.
  };

  std::vector<std::optional<RenderPipelineRecord>> renderPipelines;    //!< Pipeline slots.
  std::vector<std::optional<ComputePipelineRecord>> computePipelines;  //!< Compute pipeline slots.

  /// One submitted command buffer awaiting fence completion, with the transient render passes
  /// and framebuffers its encoding created.
  struct InFlightSubmission {
    uint64_t serial = 0;                          //!< Submission serial.
    VkFence fence = VK_NULL_HANDLE;               //!< Signaled when the submission completes.
    std::vector<VkCommandBuffer> commandBuffers;  //!< Submitted buffers, in execution order.
    std::vector<VkRenderPass> renderPasses;       //!< Transient per-pass render passes.
    std::vector<VkFramebuffer> framebuffers;      //!< Transient per-pass framebuffers.
    BufferRecord bufferWriteStaging;              //!< Packed queued-write payload.
    std::vector<BufferRecord> retiredBuffers;     //!< Upload destinations whose slots were freed.
    /// Events the submission's command buffers set as they finish; see \ref queueProgress.
    std::vector<VkEvent> progressEvents;
  };

  /// A copied host payload awaiting an ordinary submission, ordered by write call.
  struct PendingBufferWrite {
    uint32_t slotIndex = 0;      //!< Destination slot; discarded when the buffer is retired.
    uint64_t offsetBytes = 0;    //!< Destination byte offset.
    std::vector<uint8_t> bytes;  //!< Owned payload, independent of caller storage.
  };

  std::vector<PendingBufferWrite> pendingBufferWrites;  //!< Unsent writes in call order.
  uint64_t pendingBufferWriteBytes = 0;                 //!< Bytes reserved by unsent writes.
  uint64_t inFlightBufferWriteBytes = 0;                //!< Staging bytes retained by submissions.
  uint64_t bufferWriteByteBudget = kMaxBufferByteSize;  //!< Combined pending/in-flight limit.
  uint64_t bufferWriteStagingAllocations = 0;           //!< Successful packed staging allocations.
  uint64_t submittedBufferWriteBatches = 0;             //!< Submitted batches with queued writes.
  VkResult nextSubmissionFailure = VK_SUCCESS;  //!< Test-only failure before queue submission.
  uint64_t lostDeviceDrains = 0;  //!< Terminal submission failures drained before cleanup.

  /// Whether this destination has older unsent writes that a host copy must not overtake.
  bool hasPendingBufferWrite(uint32_t slotIndex) const {
    return std::ranges::any_of(pendingBufferWrites, [slotIndex](const PendingBufferWrite& write) {
      return write.slotIndex == slotIndex;
    });
  }

  /// Discards writes to a retired buffer, or writes just applied through its idle mapping.
  void discardPendingBufferWrites(uint32_t slotIndex) {
    std::erase_if(pendingBufferWrites, [&](const PendingBufferWrite& write) {
      if (write.slotIndex != slotIndex) {
        return false;
      }
      pendingBufferWriteBytes -= write.bytes.size();
      return true;
    });
  }

  /// Copies a write into the bounded queue; identical ranges coalesce at the newest position.
  Status queueBufferWrite(uint32_t slotIndex, uint64_t offsetBytes,
                          std::span<const uint8_t> bytes) {
    const auto previous =
        std::ranges::find_if(pendingBufferWrites, [&](const PendingBufferWrite& write) {
          return write.slotIndex == slotIndex && write.offsetBytes == offsetBytes &&
                 write.bytes.size() == bytes.size();
        });
    const uint64_t replacedBytes =
        previous == pendingBufferWrites.end() ? 0 : previous->bytes.size();
    const uint64_t queuedBytes = pendingBufferWriteBytes - replacedBytes + bytes.size();
    if (queuedBytes > bufferWriteByteBudget ||
        inFlightBufferWriteBytes > bufferWriteByteBudget - queuedBytes ||
        (previous == pendingBufferWrites.end() && pendingBufferWrites.size() >= 16'384)) {
      return GpuError{GpuErrorType::LimitExceeded,
                      std::format("Vulkan buffer write budget exceeded: {} queued / {} in-flight "
                                  "bytes (limit {}), {} pending writes",
                                  queuedBytes, inFlightBufferWriteBytes, bufferWriteByteBudget,
                                  pendingBufferWrites.size())};
    }
    PendingBufferWrite write{.slotIndex = slotIndex, .offsetBytes = offsetBytes};
    if (previous != pendingBufferWrites.end()) {
      write.bytes = std::move(previous->bytes);
      pendingBufferWrites.erase(previous);
    }
    write.bytes.assign(bytes.begin(), bytes.end());
    pendingBufferWrites.push_back(std::move(write));
    pendingBufferWriteBytes = queuedBytes;
    return OkStatus();
  }

  /// Applies older queued writes before an unaligned host write to an idle destination.
  void flushPendingBufferWritesToHost(uint32_t slotIndex, void* mapped) {
    for (const PendingBufferWrite& write : pendingBufferWrites) {
      if (write.slotIndex == slotIndex) {
        std::memcpy(static_cast<uint8_t*>(mapped) + write.offsetBytes, write.bytes.data(),
                    write.bytes.size());
      }
    }
    discardPendingBufferWrites(slotIndex);
  }

  /// Records accepted writes' last-use serials and releases their pending payloads.
  void commitPendingBufferWrites(uint64_t submissionSerial) {
    if (pendingBufferWrites.empty()) {
      return;
    }
    for (const PendingBufferWrite& write : pendingBufferWrites) {
      internal::FindRecord(buffers, write.slotIndex)->uploadSerial = submissionSerial;
    }
    inFlightBufferWriteBytes += pendingBufferWriteBytes;
    pendingBufferWrites.clear();
    pendingBufferWriteBytes = 0;
    ++submittedBufferWriteBatches;
  }

  /// Upload objects retained when the queue accepted the copy but its wait timed out.
  struct PendingUpload {
    VkFence fence = VK_NULL_HANDLE;                  //!< Completion fence.
    VkCommandBuffer commandBuffer = VK_NULL_HANDLE;  //!< Copy commands.
    BufferRecord staging;                            //!< Host-visible upload memory.
    uint32_t textureSlot = 0;  //!< Destination slot, until its texture is retired.
    std::optional<TextureRecord> retiredTexture;  //!< Destination released by the caller.
    /// Event the upload's command buffer sets as it finishes; see \ref queueProgress.
    VkEvent progressEvent = VK_NULL_HANDLE;
  };

  std::vector<PendingUpload> pendingUploads;  //!< Uploads awaiting fence-confirmed cleanup.

  bool deferUploadPolling = false;  //!< Test-only deferral of upload completion observations.
  /// Test-only observer of each timed-out step of a serial wait's fence wait.
  std::function<void()> fenceWaitStepHookForTest;
  std::function<void()> beforeQueueSubmitHookForTest;  //!< One-shot encode/submit test gate.

  /// Releases one completed upload and its optional retired destination.
  void releaseUpload(PendingUpload& upload, VulkanQueueRetirement retirement) {
    if (queueProgress != nullptr && upload.progressEvent != VK_NULL_HANDLE) {
      queueProgress->retire(std::span(&upload.progressEvent, 1), retirement);
      upload.progressEvent = VK_NULL_HANDLE;
    }
    destroyUploadObjects(upload.fence, upload.commandBuffer, upload.staging);
    if (upload.retiredTexture) {
      destroyTextureRecord(*upload.retiredTexture);
    }
  }

  /// Reclaims completed upload objects without waiting or advancing public submission serials.
  void pollUploads() {
    if (deferUploadPolling) {
      return;
    }
    auto it = pendingUploads.begin();
    while (it != pendingUploads.end()) {
      const VkResult status = api->vkGetFenceStatus(device, it->fence);
      if (!internal::CompletionWasProven(status)) {
        if (status != VK_NOT_READY) {
          recordError(
              std::format("vkGetFenceStatus (upload) failed with {}", VkResultToString(status)));
        }
        break;
      }
      if (status == VK_ERROR_DEVICE_LOST) {
        recordDeviceLoss("upload fence reported device loss");
      }
      releaseUpload(*it, status == VK_SUCCESS ? VulkanQueueRetirement::Completed
                                              : VulkanQueueRetirement::DeviceLost);
      it = pendingUploads.erase(it);
    }
  }

  std::vector<InFlightSubmission> inFlight;  //!< Pending submissions, ascending serial.
  uint64_t completedSerialValue = 0;         //!< Highest serial safe for native object retirement.

  /// Latched first failure (fence wait/poll errors, validation ERROR messages). Held by
  /// unique_ptr so the messenger callback's userData pointer stays stable.
  std::unique_ptr<internal::ErrorState> errorState = std::make_unique<internal::ErrorState>();

  VkDebugUtilsMessengerEXT debugMessenger = VK_NULL_HANDLE;  //!< Validation message latch.
  /// vkDestroyDebugUtilsMessengerEXT, resolved at instance creation (extension functions are
  /// not exported by the loader statically).
  PFN_vkDestroyDebugUtilsMessengerEXT destroyDebugMessengerFn = nullptr;

  /// Records the first failure (fence wait/poll error or validation error).
  void recordError(std::string message) { errorState->record(std::move(message)); }

  /// Loss condition of the root this device opens over, which the base device reports through
  /// `isLost()`; shared with every other device over that root.
  std::shared_ptr<DeviceLostState> rootLoss = std::make_shared<DeviceLostState>();

  /// Records a device loss the driver reported. The root is declared lost first, as a
  /// backend-reported loss with no wait site, and the error only then, so a waiter that sees the
  /// error also sees the loss and cannot give up first and record a timeout of its own.
  /// @param message Diagnostic for the device error and for the loss log line.
  void recordDeviceLoss(const std::string& message) {
    const bool declared = DeclareDeviceLost(*rootLoss);
    recordError(message);
    if (declared) {
      LogDeclaredDeviceLoss(message.c_str());
    }
  }

  /// Whether a child failed to prove its native work complete.
  bool surfaceLifetimeUnproven() const {
    return surfaceLifetime->unproven.load(std::memory_order_acquire);
  }

  /// The time of the clock that stalls are judged by.
  std::chrono::steady_clock::time_point progressNow() const {
    return queueProgress != nullptr ? queueProgress->now() : std::chrono::steady_clock::now();
  }

  bool hasError() const {
    return surfaceLifetimeUnproven() || errorState->hadError.load(std::memory_order_acquire);
  }

  std::string errorMessage() const {
    return surfaceLifetimeUnproven() ? "Vulkan surface destruction did not prove completion"
                                     : errorState->firstMessage();
  }

  /// The Vulkan answers behind a host mapping. Nested here because it reads the buffer slot
  /// table, whose record type is private to this implementation; the bodies are defined with the
  /// mapping hooks at the end of this file.
  class MappingHost final : public BufferMappingHost {
  public:
    /// @param device Device whose submissions decide readiness. @param impl State of \p device.
    MappingHost(VulkanDevice& device, Impl& impl) : device_(device), impl_(impl) {}

    std::span<const uint8_t> mappableBytes(uint32_t bufferSlotIndex) const override;
    uint64_t completedSubmissionSerial() const override;
    MapWaitKind waitForSubmission(uint64_t serial, double sliceSeconds) override;
    bool deviceLost() const override;

  private:
    VulkanDevice& device_;  //!< Device whose submissions decide readiness.
    Impl& impl_;            //!< Buffer slots and error state.
  };

  std::optional<MappingHost> mappingHost;          //!< Created with the first mapping.
  std::optional<BufferMappingTable> mappingTable;  //!< Open host mappings.

  /// Submits command buffers as one queue submission, with the shared one-shot native failure
  /// seam for tests.
  /// @param commandBuffers Command buffers to submit, in execution order.
  /// @param fence Fence signaled once every buffer of the submission has finished.
  /// @param wait Semaphores this submission must wait on, empty for internal work; a frame
  ///   acquired from a surface comes back before the presentation engine has finished reading
  ///   it, so the submission that writes it waits here.
  /// @param progressEvents Events the buffers set as they finish, recorded as submitted to
  ///   \ref queueProgress once the queue accepts them.
  VkResult submitToQueue(std::span<const VkCommandBuffer> commandBuffers, VkFence fence,
                         const SurfaceWaitSync& wait = {},
                         std::span<const VkEvent> progressEvents = {}, uint64_t deviceId = 0,
                         uint64_t submissionSerial = 0) {
    // One queue submission for the whole span: the buffers execute in the order given, and the
    // fence signals once, when all of them have finished.
    VkSubmitInfo submitInfo = {};
    submitInfo.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    submitInfo.commandBufferCount = static_cast<uint32_t>(commandBuffers.size());
    submitInfo.pCommandBuffers = commandBuffers.data();
    submitInfo.waitSemaphoreCount = static_cast<uint32_t>(wait.semaphores.size());
    submitInfo.pWaitSemaphores = wait.semaphores.empty() ? nullptr : wait.semaphores.data();
    submitInfo.pWaitDstStageMask = wait.stages.empty() ? nullptr : wait.stages.data();
    const VkResult injectedFailure = std::exchange(nextSubmissionFailure, VK_SUCCESS);
    if (injectedFailure != VK_SUCCESS) {
      return injectedFailure;
    }
    std::unique_lock<std::mutex> queueLock;
    if (queueMutex != nullptr) {
      queueLock = std::unique_lock<std::mutex>(*queueMutex);
    }
    // A submission without command buffers has nothing to hold, and still has to signal its fence.
    const VkResult result = commandBufferGate.paused && !commandBuffers.empty()
                                ? submitThroughGate(commandBuffers, fence, wait)
                                : api->vkQueueSubmit(queue, 1, &submitInfo, fence);
    if (result == VK_SUCCESS && queueProgress != nullptr) {
      // Recorded under the queue lock, so tracked work is noted in the order the queue runs it.
      queueProgress->noteSubmitted(progressEvents, deviceId, submissionSerial);
    }
    return result;
  }

  /// Test seam: what \ref VulkanDevice::pauseSubmissionsForTest installs. Every command buffer
  /// submitted while it is paused waits for its own turn on \ref semaphore.
  struct CommandBufferGate {
    VkSemaphore semaphore = VK_NULL_HANDLE;     //!< Timeline semaphore the turns are counted on.
    PFN_vkSignalSemaphoreKHR signal = nullptr;  //!< Host signal of \ref semaphore.
    PFN_vkDestroySemaphore destroy = nullptr;   //!< Destroys \ref semaphore.
    bool paused = false;  //!< Whether new command buffers wait for a turn. Owner thread only.
    uint64_t turns = 0;   //!< Turns handed out so far. Owner thread only.
    /// Turns handed out before the current pause began, which its release counts from.
    std::atomic<uint64_t> pausedAfter{0};
    std::mutex mutex;       //!< Guards \ref released and host access to \ref semaphore.
    uint64_t released = 0;  //!< Turns let run so far.
    /// \ref turns as other threads may read it, published once the queue accepted the turns.
    std::atomic<uint64_t> issued{0};
  };
  CommandBufferGate commandBufferGate;  //!< Test seam; inert unless paused.

  /// Submits each of \p commandBuffers as a queue submission of its own, waiting for the next turn
  /// on the test gate, so a test can let them run a few at a time. Separate submissions, because
  /// a driver may hold every batch of one submission until all of their waits are met. The fence
  /// goes with the last one, so it signals once all of them have finished, as for an ordinary
  /// submission.
  /// @param commandBuffers Command buffers to submit, in execution order.
  /// @param fence Fence signaled once every buffer has finished.
  /// @param wait Surface waits, carried by the first batch.
  VkResult submitThroughGate(std::span<const VkCommandBuffer> commandBuffers, VkFence fence,
                             const SurfaceWaitSync& wait) {
    const size_t count = commandBuffers.size();
    std::vector<std::vector<VkSemaphore>> semaphores(count);
    std::vector<std::vector<VkPipelineStageFlags>> stages(count);
    std::vector<std::vector<uint64_t>> values(count);
    std::vector<VkTimelineSemaphoreSubmitInfoKHR> timelines(count);
    std::vector<VkSubmitInfo> batches(count);
    for (size_t i = 0; i < count; ++i) {
      if (i == 0) {
        semaphores[i].assign(wait.semaphores.begin(), wait.semaphores.end());
        stages[i].assign(wait.stages.begin(), wait.stages.end());
        values[i].assign(wait.semaphores.size(), 0);  // Binary semaphores ignore their value.
      }
      semaphores[i].push_back(commandBufferGate.semaphore);
      stages[i].push_back(VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
      values[i].push_back(++commandBufferGate.turns);
      timelines[i].sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO_KHR;
      timelines[i].waitSemaphoreValueCount = static_cast<uint32_t>(values[i].size());
      timelines[i].pWaitSemaphoreValues = values[i].data();
      batches[i].sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
      batches[i].pNext = &timelines[i];
      batches[i].waitSemaphoreCount = static_cast<uint32_t>(semaphores[i].size());
      batches[i].pWaitSemaphores = semaphores[i].data();
      batches[i].pWaitDstStageMask = stages[i].data();
      batches[i].commandBufferCount = 1;
      batches[i].pCommandBuffers = &commandBuffers[i];
    }
    // Only tests hold the queue, and nothing they submit through it is expected to fail: a failure
    // partway would leave the earlier command buffers queued without the fence, which no caller
    // of a failed submission expects.
    VkResult result = VK_SUCCESS;
    for (size_t i = 0; i < count && result == VK_SUCCESS; ++i) {
      result = api->vkQueueSubmit(queue, 1, &batches[i], i + 1 == count ? fence : VK_NULL_HANDLE);
    }
    commandBufferGate.issued.store(commandBufferGate.turns, std::memory_order_release);
    return result;
  }

  /// Lets every turn up to \p turn, or every turn handed out when that is fewer, run. Callable
  /// from any thread.
  /// @param turn Highest turn to let run.
  void releaseGateThrough(uint64_t turn) {
    std::lock_guard<std::mutex> lock(commandBufferGate.mutex);
    // A timeline semaphore may not run further ahead of its waits than the device allows, so it
    // is never signalled past the turns actually handed out.
    turn = std::min(turn, commandBufferGate.issued.load(std::memory_order_acquire));
    if (commandBufferGate.semaphore == VK_NULL_HANDLE || turn <= commandBufferGate.released) {
      return;
    }
    VkSemaphoreSignalInfoKHR signal = {};
    signal.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO_KHR;
    signal.semaphore = commandBufferGate.semaphore;
    signal.value = turn;
    if (commandBufferGate.signal(device, &signal) == VK_SUCCESS) {
      commandBufferGate.released = turn;
    }
  }

  /// Latches terminal native failure and drains pending work before releasing its objects.
  /// @param result Native operation result, before any transient resources are released.
  /// @param operation Operation name included in the latched diagnostic.
  bool drainAfterDeviceLoss(VkResult result, std::string_view operation) {
    if (result != VK_ERROR_DEVICE_LOST) {
      return false;
    }
    recordDeviceLoss(std::format("{} failed with {}", operation, VkResultToString(result)));
    // Only device loss permits this otherwise unbounded wait: the lost-device wait is finite.
    std::unique_lock<std::mutex> queueLock;
    if (queueMutex != nullptr) {
      queueLock = std::unique_lock<std::mutex>(*queueMutex);
    }
    if (!internal::CompletionWasProven(api->vkDeviceWaitIdle(device))) {
      return false;
    }
    ++lostDeviceDrains;
    return true;
  }

  /// Destroys the debug-utils messenger; must run before the instance is destroyed.
  void destroyDebugMessenger() {
    if (debugMessenger != VK_NULL_HANDLE && destroyDebugMessengerFn != nullptr &&
        instance != VK_NULL_HANDLE) {
      destroyDebugMessengerFn(instance, debugMessenger, nullptr);
      debugMessenger = VK_NULL_HANDLE;
    }
  }

  /// Destroys the transient objects and command buffer of a completed submission.
  void releaseSubmission(InFlightSubmission& submission, VulkanQueueRetirement retirement) {
    if (queueProgress != nullptr) {
      queueProgress->retire(submission.progressEvents, retirement);
    }
    inFlightBufferWriteBytes -= submission.bufferWriteStaging.byteSize;
    destroyBufferRecord(submission.bufferWriteStaging);
    for (BufferRecord& record : submission.retiredBuffers) {
      destroyBufferRecord(record);
    }
    for (VkFramebuffer framebuffer : submission.framebuffers) {
      api->vkDestroyFramebuffer(device, framebuffer, nullptr);
    }
    for (VkRenderPass renderPass : submission.renderPasses) {
      api->vkDestroyRenderPass(device, renderPass, nullptr);
    }
    if (!submission.commandBuffers.empty()) {
      api->vkFreeCommandBuffers(device, commandPool,
                                static_cast<uint32_t>(submission.commandBuffers.size()),
                                submission.commandBuffers.data());
    }
    if (submission.fence != VK_NULL_HANDLE) {
      api->vkDestroyFence(device, submission.fence, nullptr);
    }
  }

  /// Polls pending fences in submission order, releasing completed submissions and advancing
  /// the monotonic completed-serial counter. Stops at the first unsignaled fence (fences on one
  /// queue signal in submission order).
  void pollCompleted() {
    if (executionUncertain || surfaceLifetimeUnproven()) {
      return;
    }
    pollUploads();
    size_t releasedCount = 0;
    for (InFlightSubmission& submission : inFlight) {
      const VkResult status = api->vkGetFenceStatus(device, submission.fence);
      if (internal::CompletionWasProven(status)) {
        if (status == VK_ERROR_DEVICE_LOST) {
          recordDeviceLoss("submission fence reported device loss");
        }
        releaseSubmission(submission, status == VK_SUCCESS ? VulkanQueueRetirement::Completed
                                                           : VulkanQueueRetirement::DeviceLost);
        completedSerialValue = submission.serial;
        ++releasedCount;
      } else {
        if (status != VK_NOT_READY) {
          recordError(std::format("vkGetFenceStatus failed with {}", VkResultToString(status)));
        }
        break;
      }
    }
    if (releasedCount > 0) {
      inFlight.erase(inFlight.begin(), inFlight.begin() + static_cast<ptrdiff_t>(releasedCount));
    }
  }

  /// The earliest in-flight submission whose completion covers \p serial, or null when no
  /// submission through that serial is in flight. @param serial Serial to cover.
  const InFlightSubmission* firstInFlightThrough(uint64_t serial) const {
    const auto found = std::ranges::find_if(
        inFlight,
        [serial](const InFlightSubmission& submission) { return submission.serial >= serial; });
    return found == inFlight.end() ? nullptr : &*found;
  }

  /// Waits for \p fence for up to \p timeoutSeconds in all, for a caller whose deadline is its
  /// own; see \ref WaitForFencesWhileQueueProgresses. A loss another device over the root declares
  /// while the wait is blocked ends it too, and an exhausted budget ends as
  /// \ref FenceProgressWaitEnd::Stalled. Records nothing; each caller decides what its outcome
  /// means.
  /// @param fence Fence to wait for.
  /// @param timeoutSeconds Budget in seconds, already bounded by the caller.
  FenceProgressWait waitForFenceUnlessLost(VkFence fence, double timeoutSeconds) {
    return WaitForFencesWhileQueueProgresses(
        *api, device, std::span(&fence, 1), /*progress=*/nullptr, rootLoss.get(),
        std::chrono::duration_cast<std::chrono::steady_clock::duration>(
            std::chrono::duration<double>(std::max(timeoutSeconds, 0.0))),
        fenceWaitStepHookForTest);
  }

  /// Waits for \p fence until it signals, giving up once the shared queue has made no progress
  /// for \p stallBound; see \ref WaitForFencesWhileQueueProgresses. A loss another device over
  /// the root declares ends it too. Records nothing.
  /// @param fence Fence to wait for.
  /// @param stallBound Longest the queue may go without progress.
  FenceProgressWait waitForFenceWhileQueueProgresses(VkFence fence,
                                                     std::chrono::milliseconds stallBound) {
    return WaitForFencesWhileQueueProgresses(*api, device, std::span(&fence, 1), queueProgress,
                                             rootLoss.get(), stallBound, fenceWaitStepHookForTest);
  }

  /// Records a fence wait that failed with \p result. @param result Native result of the wait.
  void recordFenceWaitFailure(VkResult result, uint64_t requestedSerial,
                              const InFlightSubmission* target) {
    const VulkanQueueProgressSnapshot progress =
        queueProgress != nullptr ? queueProgress->snapshot() : VulkanQueueProgressSnapshot{};
    std::string message = std::format(
        "vkWaitForFences failed with {}; requested_serial={} covering_serial={} {}",
        VkResultToString(result), requestedSerial, target != nullptr ? target->serial : 0,
        internal::DescribeQueueProgress(progress));
    if (result == VK_ERROR_DEVICE_LOST) {
      recordDeviceLoss(message);
    } else {
      recordError(std::move(message));
    }
  }

  /// Allocates one primary command buffer from the pool.
  Result<VkCommandBuffer> allocateCommandBuffer() {
    if (hasError()) {
      return GpuError{GpuErrorType::InvalidState, errorMessage()};
    }
    VkCommandBufferAllocateInfo allocateInfo = {};
    allocateInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    allocateInfo.commandPool = commandPool;
    allocateInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    allocateInfo.commandBufferCount = 1;
    VkCommandBuffer commandBuffer = VK_NULL_HANDLE;
    if (const VkResult result =
            api->vkAllocateCommandBuffers(device, &allocateInfo, &commandBuffer);
        result != VK_SUCCESS) {
      return internal::VkError("vkAllocateCommandBuffers", result);
    }
    return commandBuffer;
  }

  /// Creates a buffer and binds it to memory from the allocator. Used for both RHI buffers and
  /// internal upload staging, so both benefit from whatever the allocator does.
  Result<BufferRecord> createHostVisibleBuffer(VkDeviceSize byteSize, VkBufferUsageFlags usage,
                                               std::string_view label) {
    BufferRecord record;
    record.byteSize = byteSize;

    VkBufferCreateInfo bufferInfo = {};
    bufferInfo.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bufferInfo.size = byteSize;
    bufferInfo.usage = usage;
    bufferInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (const VkResult result = api->vkCreateBuffer(device, &bufferInfo, nullptr, &record.buffer);
        result != VK_SUCCESS) {
      return GpuError{
          GpuErrorType::InvalidState,
          std::format("vkCreateBuffer for '{}' failed with {}", label, VkResultToString(result))};
    }

    Result<BufferAllocation> allocation =
        bufferAllocator->allocate(*api, device, record.buffer, label);
    if (allocation.hasError()) {
      destroyBufferRecord(record);
      return std::move(allocation).error();
    }
    record.allocation = std::move(allocation).result();
    return record;
  }

  /// Destroys a buffer record's Vulkan objects (mapping is released implicitly by the free).
  void destroyBufferRecord(BufferRecord& record) {
    if (record.buffer != VK_NULL_HANDLE) {
      api->vkDestroyBuffer(device, record.buffer, nullptr);
      record.buffer = VK_NULL_HANDLE;
    }
    if (bufferAllocator != nullptr) {
      bufferAllocator->release(*api, device, record.allocation);
    }
  }

  /// Destroys a texture record's Vulkan objects.
  void destroyTextureRecord(TextureRecord& record) {
    if (record.allocation) {
      record.allocation.reset();
      record.image = VK_NULL_HANDLE;
      record.memory = VK_NULL_HANDLE;
      return;
    }
    if (!record.ownsImage) {
      record.image = VK_NULL_HANDLE;
      return;
    }
    if (record.image != VK_NULL_HANDLE) {
      api->vkDestroyImage(device, record.image, nullptr);
      record.image = VK_NULL_HANDLE;
    }
    if (record.memory != VK_NULL_HANDLE) {
      api->vkFreeMemory(device, record.memory, nullptr);
      record.memory = VK_NULL_HANDLE;
    }
  }

  /// Refuses teardown while any child is untracked or has failed its own destruction proof.
  bool ownsEverySurface() const {
    if (surfaceLifetimeUnproven()) {
      return false;
    }
    size_t owned =
        std::ranges::count_if(surfaces, [](const auto& surface) { return surface != nullptr; });
    for (VulkanSwapchain* surface = retainedSurfaces.get(); surface;
         surface = surface->retainedNextForPreparation()) {
      ++owned;
    }
    return surfaceLifetime->liveChildren.load(std::memory_order_acquire) == owned;
  }

  /// Proves ordinary submissions and internal uploads complete without releasing their objects.
  bool prepareSubmissionsForDestruction() {
    for (const InFlightSubmission& submission : inFlight) {
      if (!proveFenceCompleteForTeardown(submission.fence)) {
        return false;
      }
    }
    for (const PendingUpload& upload : pendingUploads) {
      if (!proveFenceCompleteForTeardown(upload.fence)) {
        return false;
      }
    }
    return true;
  }

  /// Waits for \p fence at teardown. A device-lost result proves the work will never run again,
  /// and it is declared to the root, since it may be the first any device over the root saw of
  /// the loss. @param fence Fence of work this device still owns.
  /// @return True when the fence's work is proven complete.
  bool proveFenceCompleteForTeardown(VkFence fence) {
    // However long the work ahead of it takes, as long as the queue keeps finishing work: giving
    // up leaves the device's whole ownership graph retained until the process exits. A declared
    // loss does not end it, because only a signalled fence proves the work complete. After a
    // submission whose completion is unknown, its work may be on the queue without the progress
    // record knowing, so the wait gets a fixed budget instead.
    const VkResult result =
        WaitForFencesWhileQueueProgresses(*api, device, std::span(&fence, 1),
                                          executionUncertain ? nullptr : queueProgress,
                                          /*rootLoss=*/nullptr, teardownStallTimeout)
            .result;
    if (result == VK_ERROR_DEVICE_LOST) {
      recordDeviceLoss("teardown fence wait reported device loss");
    }
    return internal::CompletionWasProven(result);
  }

  /// Proves every native user complete before any part of the ownership graph is released.
  bool prepareForDestruction() {
    if (!ownsEverySurface()) {
      return false;
    }
    if (device == VK_NULL_HANDLE) {
      return true;
    }
    if (!prepareSubmissionsForDestruction()) {
      return false;
    }
    for (const std::unique_ptr<VulkanSwapchain>& surface : surfaces) {
      if (surface && surface->prepareForDestruction().hasError()) {
        return false;
      }
    }
    for (VulkanSwapchain* surface = retainedSurfaces.get(); surface;
         surface = surface->retainedNextForPreparation()) {
      if (surface->prepareForDestruction().hasError()) {
        return false;
      }
    }
    return ownsEverySurface();
  }

  /// Releases graphics and compute pipelines before their shared layouts.
  void destroyPipelines() {
    for (std::optional<RenderPipelineRecord>& record : renderPipelines) {
      if (record.has_value()) {
        if (record->pipeline != VK_NULL_HANDLE) {
          api->vkDestroyPipeline(device, record->pipeline, nullptr);
        }
        if (record->compatRenderPass != VK_NULL_HANDLE) {
          api->vkDestroyRenderPass(device, record->compatRenderPass, nullptr);
        }
        record.reset();  // Releases the retained pipeline layout.
      }
    }
    renderPipelines.clear();
    for (std::optional<ComputePipelineRecord>& record : computePipelines) {
      if (record.has_value()) {
        if (record->pipeline != VK_NULL_HANDLE) {
          api->vkDestroyPipeline(device, record->pipeline, nullptr);
        }
        record.reset();  // Releases the retained pipeline layout.
      }
    }
    computePipelines.clear();
    pipelineLayouts.clear();  // Releases the remaining VkPipelineLayout handles.
  }

  void destroySubmissionAndUploadRecords() {
    for (InFlightSubmission& submission : inFlight) {
      releaseSubmission(submission, rootLoss->lost.load(std::memory_order_acquire)
                                        ? VulkanQueueRetirement::DeviceLost
                                        : VulkanQueueRetirement::Completed);
    }
    inFlight.clear();
    for (PendingUpload& upload : pendingUploads) {
      releaseUpload(upload, rootLoss->lost.load(std::memory_order_acquire)
                                ? VulkanQueueRetirement::DeviceLost
                                : VulkanQueueRetirement::Completed);
    }
    pendingUploads.clear();
  }

  void destroyShadersAndBindings() {
    for (VkShaderModule module : shaderModules) {
      if (module != VK_NULL_HANDLE) {
        api->vkDestroyShaderModule(device, module, nullptr);
      }
    }
    shaderModules.clear();
    for (std::optional<BindGroupRecord>& record : bindGroups) {
      if (record.has_value() && record->pool != VK_NULL_HANDLE) {
        api->vkDestroyDescriptorPool(device, record->pool, nullptr);
      }
    }
    bindGroups.clear();
    for (std::optional<BindGroupLayoutRecord>& record : bindGroupLayouts) {
      if (record.has_value() && record->layout != VK_NULL_HANDLE) {
        api->vkDestroyDescriptorSetLayout(device, record->layout, nullptr);
      }
    }
    bindGroupLayouts.clear();
    for (VkSampler sampler : samplers) {
      if (sampler != VK_NULL_HANDLE) {
        api->vkDestroySampler(device, sampler, nullptr);
      }
    }
    samplers.clear();
  }

  void destroyTexturesAndBuffers() {
    for (std::optional<TextureViewRecord>& record : textureViews) {
      if (record.has_value() && record->view != VK_NULL_HANDLE) {
        api->vkDestroyImageView(device, record->view, nullptr);
      }
    }
    textureViews.clear();
    for (std::optional<TextureRecord>& record : textures) {
      if (record.has_value()) {
        destroyTextureRecord(*record);
      }
    }
    textures.clear();
    for (std::optional<BufferRecord>& record : buffers) {
      if (record.has_value()) {
        destroyBufferRecord(*record);
      }
    }
    buffers.clear();
  }

  /// A swapchain must release its command buffers before the pool, then its surfaces before the
  /// instance. A failed child-lifetime proof keeps the remaining native graph alive.
  bool destroySurfacesAndCommandPool() {
    surfaces.clear();
    while (retainedSurfaces) {
      std::unique_ptr<VulkanSwapchain> surface = std::move(retainedSurfaces);
      retainedSurfaces = surface->retainedNext();
    }
    if (surfaceLifetimeUnproven() ||
        surfaceLifetime->liveChildren.load(std::memory_order_acquire) != 0) {
      return false;
    }
    if (commandPool != VK_NULL_HANDLE) {
      api->vkDestroyCommandPool(device, commandPool, nullptr);
      commandPool = VK_NULL_HANDLE;
    }
    return true;
  }

  void destroyNativeOwner() {
    if (nativeRoot != nullptr) {
      // Every sibling retains the shared native device until its own objects are gone.
      destroyDebugMessenger();
      nativeRoot.reset();
    } else {
      ownedTestQueueProgress.reset();
      queueProgress = nullptr;
      if (device != VK_NULL_HANDLE) {
        api->vkDestroyDevice(device, nullptr);
      }
      destroyDebugMessenger();
      if (instance != VK_NULL_HANDLE) {
        api->vkDestroyInstance(instance, nullptr);
      }
    }
    device = VK_NULL_HANDLE;
    instance = VK_NULL_HANDLE;
    queue = VK_NULL_HANDLE;
  }

  /// Destroys every remaining native object after the complete graph passed preparation.
  bool teardown() {
    if (!ownsEverySurface()) {
      return false;
    }
    if (device == VK_NULL_HANDLE) {
      destroyNativeOwner();
      return true;
    }

    destroySubmissionAndUploadRecords();
    if (commandBufferGate.semaphore != VK_NULL_HANDLE) {
      // Every batch that waited on it is complete: its submission's fence was proven above.
      commandBufferGate.destroy(device, commandBufferGate.semaphore, nullptr);
      commandBufferGate.semaphore = VK_NULL_HANDLE;
    }
    destroyPipelines();
    destroyShadersAndBindings();
    destroyTexturesAndBuffers();

    // After the views and images above, because a view of a swapchain image must be destroyed
    // before the swapchain that owns the image, and before the command pool and instance below,
    // because a swapchain frees command buffers out of that pool and destroys its surface out of
    // the instance.
    if (!destroySurfacesAndCommandPool()) {
      return false;
    }

    destroyNativeOwner();
    return true;
  }

  // == Presentation ============================================================================

  bool presentationEnabled = false;     //!< Whether swapchain support was requested at creation.
  bool headlessSurfaceEnabled = false;  //!< Whether headless surfaces were enabled with it.

  std::vector<std::unique_ptr<VulkanSwapchain>> surfaces;  //!< Surface slots.
  std::unique_ptr<VulkanSwapchain> retainedSurfaces;       //!< Failed explicit destructions.
  std::function<void()> beforeExternalSurfaceQueryForTest;
  /// Texture slot each surface's acquired frame occupies, empty while it holds none.
  std::vector<std::optional<uint32_t>> surfaceTextureSlots;

  /// The surface at \p slotIndex, or null when that slot holds none.
  /// @param slotIndex Surface slot.
  VulkanSwapchain* surfaceAt(uint32_t slotIndex) const {
    return slotIndex < surfaces.size() ? surfaces[slotIndex].get() : nullptr;
  }

  /// Borrowed objects a swapchain works through.
  VulkanSurfaceContext surfaceContext() const {
    return VulkanSurfaceContext{api,        instance,         physicalDevice, device,
                                queue,      queueFamilyIndex, commandPool,    surfaceLifetime,
                                queueMutex, rootLoss,         queueProgress};
  }

  /// Waits taken from surfaces for one submission, and the surfaces they came from.
  struct ClaimedSurfaceWaits {
    SurfaceWaitSync sync;                //!< Semaphores and stages for the submission.
    std::vector<uint32_t> surfaceSlots;  //!< Surfaces each semaphore came from, index-matched.
  };

  /// The waits owed by the surfaces whose frames \p usedTextureSlots says this submission writes.
  ///
  /// Only those: a submission that draws into one surface's frame says nothing about when another
  /// surface's frame is safe to write, and sweeping up the second surface's wait here would leave
  /// its own first writer carrying none.
  ///
  /// @param usedTextureSlots Texture slots this submission's recorded commands name.
  ClaimedSurfaceWaits claimSurfaceWaits(const std::vector<uint32_t>& usedTextureSlots) {
    ClaimedSurfaceWaits claimed;
    for (uint32_t surfaceSlot = 0; surfaceSlot < surfaces.size(); ++surfaceSlot) {
      VulkanSwapchain* surface = surfaces[surfaceSlot].get();
      if (surface == nullptr || !surface->frameTextureSlot().has_value()) {
        continue;
      }
      const uint32_t frameSlot = *surface->frameTextureSlot();
      if (std::ranges::find(usedTextureSlots, frameSlot) == usedTextureSlots.end()) {
        continue;
      }

      SurfaceWaitSync wait = surface->takeAcquireWait();
      for (size_t i = 0; i < wait.semaphores.size(); ++i) {
        claimed.sync.semaphores.push_back(wait.semaphores[i]);
        claimed.sync.stages.push_back(wait.stages[i]);
        claimed.surfaceSlots.push_back(surfaceSlot);
      }
    }
    return claimed;
  }

  /// Gives claimed waits back to the surfaces they came from, for a submission the queue refused.
  /// @param claimed Waits taken for that submission.
  void returnSurfaceWaits(const ClaimedSurfaceWaits& claimed) {
    for (size_t i = 0; i < claimed.surfaceSlots.size(); ++i) {
      if (VulkanSwapchain* surface = surfaceAt(claimed.surfaceSlots[i]); surface != nullptr) {
        surface->restoreAcquireWait(claimed.sync.semaphores[i]);
      }
    }
  }

  /// Texture slots the submission being encoded has named, in encounter order with repeats.
  ///
  /// Recorded by \ref transitionTexture, which every texture use passes through, including the
  /// uses whose layout already matches and so record no barrier.
  std::vector<uint32_t> encodedTextureSlots;

  /// Forgets the texture slot a surface's frame occupied, clearing the slot itself only while it
  /// still names \p frameImage - the caller may have destroyed the frame's handle already, and
  /// the runtime hands a released slot to the next texture.
  /// @param slotIndex Surface slot. @param frameImage Image the frame handed out, or null.
  void releaseFrameTextureSlot(uint32_t slotIndex, VkImage frameImage) {
    const std::optional<uint32_t> textureSlot = slotIndex < surfaceTextureSlots.size()
                                                    ? surfaceTextureSlots[slotIndex]
                                                    : std::optional<uint32_t>();
    if (textureSlot.has_value() && frameImage != VK_NULL_HANDLE) {
      if (TextureRecord* record = internal::FindRecord(textures, *textureSlot);
          record != nullptr && record->image == frameImage) {
        textures[*textureSlot].reset();
        syncStates.forget(*textureSlot);
      }
    }
    internal::SetSlot(surfaceTextureSlots, slotIndex, std::optional<uint32_t>());
  }

  /// Mutable state threaded through the encoding of one command stream.
  struct EncodingState {
    VkCommandBuffer commandBuffer = VK_NULL_HANDLE;  //!< Command buffer being recorded.
    /// Every command buffer allocated for this submission, in execution order; the one being
    /// recorded is the last of them.
    std::vector<VkCommandBuffer> commandBuffers;
    std::vector<VkRenderPass> transientRenderPasses;   //!< Render passes created while encoding.
    std::vector<VkFramebuffer> transientFramebuffers;  //!< Framebuffers created while encoding.
    /// Events the encoded command buffers set as they finish, one each; see \ref queueProgress.
    std::vector<VkEvent> progressEvents;
    bool inRenderPass = false;        //!< True between begin and end pass.
    bool inComputePass = false;       //!< True between begin and end compute pass.
    BufferRecord bufferWriteStaging;  //!< Staging released on encoding failure.
    Extent2d passExtent;              //!< Extent of the active pass.
    const RenderPipelineRecord* currentPipeline = nullptr;  //!< Pipeline bound in the pass.
    /// Compute pipeline bound in the active compute pass.
    const ComputePipelineRecord* currentComputePipeline = nullptr;
    /// Groups bound by index; their records remain live throughout command encoding.
    std::array<const BindGroupRecord*, kMaxBindGroups> boundGroups = {};
    /// Recorded index binding whose native bind waits for the first nonzero indexed draw.
    struct PendingIndexBinding {
      VkBuffer buffer = VK_NULL_HANDLE;              //!< Buffer to bind.
      VkDeviceSize offsetBytes = 0;                  //!< Byte offset of the first index.
      VkIndexType indexType = VK_INDEX_TYPE_UINT16;  //!< Width of each index.
    };
    /// vkCmdBindIndexBuffer requires offset < buffer size, but the encoder accepts a binding
    /// exactly at the end as an empty range; only a nonzero draw proves the range nonempty.
    std::optional<PendingIndexBinding> pendingIndexBinding;
  };

  /// Packs and records pending writes before the command stream without consuming the queue.
  /// @param state Encoding state that owns the staging buffer until submission succeeds.
  Status encodePendingBufferWrites(EncodingState& state);

  /// Records the barrier that puts \p textureSlot into \p usage, if one is needed, and stages
  /// the state it leaves behind.
  ///
  /// A barrier is recorded when the layout changes, and also when the image was last written
  /// even though its layout does not change: two compute passes writing the same storage texture
  /// stay in one layout throughout and still need the second to wait for the first.
  ///
  /// @param commandBuffer Command buffer to record into.
  /// @param textureSlot Texture slot being transitioned.
  /// @param record Texture record backing the slot.
  /// @param usage Usage the texture is about to be put to.
  void transitionTexture(VkCommandBuffer commandBuffer, uint32_t textureSlot,
                         const TextureRecord& record, TextureUsageKind usage);

  /// Destroys the render passes, framebuffers, and command buffer created for an encoding that
  /// will not be submitted.
  /// @param state Encoding state.
  void destroyTransientEncodingObjects(EncodingState& state);

  /// Releases an encoding whose queue ownership has been excluded or drained.
  void discardEncoding(EncodingState& state) {
    syncStates.discardStaged();
    destroyTransientEncodingObjects(state);
    destroyBufferRecord(state.bufferWriteStaging);
    if (queueProgress != nullptr) {
      queueProgress->releaseUnsubmitted(state.progressEvents);
    }
    state.progressEvents.clear();
  }

  /// Allocates and records one command buffer of a submission, leaving it unsubmitted.
  /// @param state Encoding state the buffer is appended to.
  /// @param commands Commands to record, in recording order.
  /// @param encodeQueuedWrites Whether to record the queued writes ahead of \p commands.
  Status encodeSubmittedCommandBuffer(EncodingState& state, std::span<const Command> commands,
                                      bool encodeQueuedWrites);

  /// Transfers encoded objects to queue ownership or frees a proven rejected submission.
  Status finishSubmission(uint64_t runtimeDeviceId, uint64_t submissionSerial, EncodingState& state,
                          VkFence fence);

  /// Transitions the textures in one bind group to their descriptor layouts.
  /// @param state Encoding state.
  /// @param group Bind group whose textures are about to be used.
  void transitionBoundTextures(EncodingState& state, const BindGroupRecord& group);

  /// Transitions every texture the upcoming render pass binds to its descriptor layout:
  /// sampled textures to SHADER_READ_ONLY_OPTIMAL and storage textures to GENERAL. These layout
  /// changes must precede vkCmdBeginRenderPass, so the render commands are scanned in advance.
  /// @param state Encoding state.
  /// @param commands Full command stream.
  /// @param beginIndex Index of the begin-pass command.
  void transitionRenderPassBoundTextures(EncodingState& state, std::span<const Command> commands,
                                         size_t beginIndex);

  /// Creates the pass's render pass and framebuffer, transitions its attachments, and begins it
  /// with the WebGPU-style full-attachment viewport and scissor.
  /// @param state Encoding state.
  /// @param beginPass Recorded begin-pass command.
  Status beginEncodedRenderPass(EncodingState& state, const BeginRenderPassCommand& beginPass);

  /// Binds a recorded pipeline.
  /// @param state Encoding state.
  /// @param setPipeline Recorded command.
  Status encodeSetPipeline(EncodingState& state, const SetPipelineCommand& setPipeline);

  /// Records a recorded bind group for lazy binding at draw.
  /// @param state Encoding state.
  /// @param setBindGroup Recorded command.
  Status encodeSetBindGroup(EncodingState& state, const SetBindGroupCommand& setBindGroup);

  /// Binds a recorded vertex buffer.
  /// @param state Encoding state.
  /// @param setVertexBuffer Recorded command.
  Status encodeSetVertexBuffer(EncodingState& state, const SetVertexBufferCommand& setVertexBuffer);

  /// Records an index binding; the native bind is issued by the first nonzero indexed draw.
  /// @param state Encoding state.
  /// @param setIndexBuffer Recorded command.
  Status encodeSetIndexBuffer(EncodingState& state, const SetIndexBufferCommand& setIndexBuffer);

  /// Sets an explicit scissor rectangle.
  /// @param state Encoding state.
  /// @param setScissor Recorded command.
  Status encodeSetScissorRect(EncodingState& state, const SetScissorRectCommand& setScissor);

  /// Sets an explicit viewport, keeping the pass's y-flip.
  /// @param state Encoding state.
  /// @param setViewport Recorded command.
  Status encodeSetViewport(EncodingState& state, const SetViewportCommand& setViewport);

  /// Binds every descriptor set the pipeline layout declares and issues the draw.
  /// @param state Encoding state.
  /// @param draw Recorded command.
  Status encodeDraw(EncodingState& state, const DrawCommand& draw);

  /// Binds every descriptor set the pipeline layout declares and issues the indexed draw.
  /// @param state Encoding state.
  /// @param draw Recorded command.
  Status encodeDrawIndexed(EncodingState& state, const DrawIndexedCommand& draw);

  /// Binds every descriptor set the active pipeline layout declares, shared by both draws.
  /// @param state Encoding state.
  /// @param operation Operation name for diagnostics.
  Status bindDrawDescriptorSets(EncodingState& state, std::string_view operation);

  /// Ends the active render pass and resets the per-pass binding state.
  /// @param state Encoding state.
  Status encodeEndRenderPass(EncodingState& state);

  /// Records a texture-to-buffer copy plus the barriers that make it visible to host reads.
  /// @param state Encoding state.
  /// @param copy Recorded command.
  Status encodeCopyTextureToBuffer(EncodingState& state, const CopyTextureToBufferCommand& copy);
  Status encodeCopyTextureToTexture(EncodingState& state, const CopyTextureToTextureCommand& copy);

  /// Encodes a render-pass command, or returns empty when the command is not one.
  /// @param state Encoding state.
  /// @param commands Full command stream, for the begin-pass pre-scan.
  /// @param commandIndex Index of the command to encode.
  std::optional<Status> encodeRenderCommand(EncodingState& state, std::span<const Command> commands,
                                            size_t commandIndex);

  /// Opens a compute pass; the barriers its bindings need were recorded before it began.
  /// @param state Encoding state.
  Status beginEncodedComputePass(EncodingState& state);

  /// Binds a recorded compute pipeline.
  /// @param state Encoding state. @param setPipeline Recorded command.
  Status encodeSetComputePipeline(EncodingState& state,
                                  const SetComputePipelineCommand& setPipeline);

  /// Binds every descriptor set the compute pipeline layout declares and issues the dispatch.
  /// @param state Encoding state. @param dispatch Recorded command.
  Status encodeDispatchWorkgroups(EncodingState& state, const DispatchWorkgroupsCommand& dispatch);

  /// Ends the compute pass, making its shader writes visible to everything that follows.
  /// @param state Encoding state.
  Status encodeEndComputePass(EncodingState& state);

  /// Encodes a compute-pass command, or returns empty when the command is not one.
  /// @param state Encoding state.
  /// @param commands Full command stream, for the begin-pass pre-scan.
  /// @param commandIndex Index of the command to encode.
  std::optional<Status> encodeComputeCommand(EncodingState& state,
                                             std::span<const Command> commands,
                                             size_t commandIndex);

  /// Encodes a copy command, or returns empty when \p command is not one.
  /// @param state Encoding state. @param command Recorded command.
  std::optional<Status> encodeCopyCommand(EncodingState& state, const Command& command);

  /// Encodes one recorded command.
  /// @param state Encoding state.
  /// @param commands Full command stream, for the begin-pass pre-scan.
  /// @param commandIndex Index of the command to encode.
  Status encodeCommand(EncodingState& state, std::span<const Command> commands,
                       size_t commandIndex);

  /// Encodes a complete validated stream, preserving the first failure.
  /// @param state Per-submission encoding state.
  /// @param commands Commands to encode in order.
  Status encodeCommands(EncodingState& state, std::span<const Command> commands);

  /// The synchronization state of every live texture, staged during an encode and committed
  /// only once its submission reached the queue.
  TextureSyncStateTable syncStates;

  /// Opt-in image barrier history. Disengaged during normal device use.
  std::optional<std::vector<RecordedImageBarrierForTest>> recordedBarriers;
  /// Set by the test seam; makes the next internal upload report failure at the named point.
  std::optional<UploadFailureModeForTest> uploadFailureMode;

  /// Destroys the transient objects of a staged upload, in reverse creation order.
  /// @param fence Upload fence, or null.
  /// @param commandBuffer Upload command buffer, or null.
  /// @param staging Staging buffer record.
  void destroyUploadObjects(VkFence fence, VkCommandBuffer commandBuffer, BufferRecord& staging);

  /// Records the staged buffer-to-image copy plus the transitions around it, staging the state
  /// they leave the image in.
  /// @param commandBuffer Command buffer to record into.
  /// @param textureSlot Slot of the destination texture.
  /// @param texture Destination texture record.
  /// @param stagingBuffer Buffer holding the upload bytes.
  /// @param dataLayout Row layout of the upload bytes.
  /// @param writeSize Destination extent in texels.
  /// @param destinationOrigin Top-left destination texel the copy writes to.
  void recordTextureUploadCopy(VkCommandBuffer commandBuffer, uint32_t textureSlot,
                               const TextureRecord& texture, VkBuffer stagingBuffer,
                               const TexelCopyBufferLayout& dataLayout, const Extent2d& writeSize,
                               const Origin2d& destinationOrigin);

  /// Begins, records (including its queue-progress event), and ends a staged upload command buffer.
  /// @param commandBuffer Allocated upload command buffer.
  /// @param textureSlot Slot of the destination texture.
  /// @param texture Destination texture record.
  /// @param stagingBuffer Buffer holding the upload bytes.
  /// @param dataLayout Row layout of the upload bytes.
  /// @param writeSize Destination extent in texels.
  /// @param destinationOrigin Top-left destination texel the copy writes to.
  /// @param progressEvent Receives the acquired queue-progress event, or null.
  Status recordTextureUploadCommandBuffer(VkCommandBuffer commandBuffer, uint32_t textureSlot,
                                          const TextureRecord& texture, VkBuffer stagingBuffer,
                                          const TexelCopyBufferLayout& dataLayout,
                                          const Extent2d& writeSize,
                                          const Origin2d& destinationOrigin,
                                          VkEvent& progressEvent);

  /// Returns an upload's queue-progress event to \ref queueProgress, retiring it if submitted or
  /// releasing it unsubmitted otherwise.
  /// @param progressEvent Event handle to release; cleared to `VK_NULL_HANDLE`.
  /// @param submitted Whether the queue accepted the upload submission.
  void releaseUploadProgressEvent(
      VkEvent& progressEvent, bool submitted,
      VulkanQueueRetirement retirement = VulkanQueueRetirement::Completed);

  /// Retains accepted upload objects on an unproven wait, otherwise releases them.
  /// @param slotIndex Destination texture slot. @param commandBuffer Recorded upload.
  /// @param fence Receives the upload fence. @param staging Upload staging allocation.
  /// @param progressEvent Queue-progress event recorded in \p commandBuffer, or null.
  /// @param reachedQueue Receives whether committed image transitions must be preserved.
  Status finishTextureUpload(uint32_t slotIndex, VkCommandBuffer commandBuffer, VkFence& fence,
                             BufferRecord& staging, VkEvent progressEvent, bool& reachedQueue);

  /// Creates \p fence, submits \p commandBuffer on it, and waits for completion.
  /// @param commandBuffer Recorded upload command buffer. @param fence Receives the created fence.
  /// @param progressEvent Queue-progress event recorded in \p commandBuffer, or null.
  /// @param objectsStillInUse Receives whether upload objects must remain alive.
  /// @param reachedQueue Receives whether the queue accepted the upload.
  Status submitAndWaitTextureUpload(VkCommandBuffer commandBuffer, VkFence& fence,
                                    VkEvent progressEvent, bool& objectsStillInUse,
                                    bool& reachedQueue);

  /// Waits for the upload fence \p fence. The wait ends early when a device over the root
  /// declares the root lost, and anything but a signalled fence leaves the upload's objects owned.
  /// @param fence Fence of the submitted upload.
  /// @param objectsStillInUse Set when the upload's objects must remain alive.
  Status waitForTextureUpload(VkFence fence, bool& objectsStillInUse);

  /// Destroys the Vulkan buffer backing \p slotIndex, if any.
  /// @param slotIndex Buffer slot.
  void destroyBufferSlot(uint32_t slotIndex);

  /// Dispatches native resource destruction after the caller proves ownership permits it.
  void destroyResourceSlot(std::string_view resourceName, uint32_t slotIndex);
  /// Destroys the Vulkan image backing \p slotIndex, if any.
  /// @param slotIndex Texture slot.
  void destroyTextureSlot(uint32_t slotIndex);
  /// Destroys the Vulkan image view backing \p slotIndex, if any.
  /// @param slotIndex Texture view slot.
  void destroyTextureViewSlot(uint32_t slotIndex);
  /// Destroys the Vulkan sampler backing \p slotIndex, if any.
  /// @param slotIndex Sampler slot.
  void destroySamplerSlot(uint32_t slotIndex);
  /// Destroys the Vulkan descriptor set layout backing \p slotIndex, if any.
  /// @param slotIndex Bind group layout slot.
  void destroyBindGroupLayoutSlot(uint32_t slotIndex);
  /// Destroys the descriptor pool backing \p slotIndex, which frees its descriptor set.
  /// @param slotIndex Bind group slot.
  void destroyBindGroupSlot(uint32_t slotIndex);
  /// Drops the slot's reference to the shared Vulkan pipeline layout.
  /// @param slotIndex Pipeline layout slot.
  void destroyPipelineLayoutSlot(uint32_t slotIndex);
  /// Destroys the Vulkan shader module backing \p slotIndex, if any.
  /// @param slotIndex Shader module slot.
  void destroyShaderModuleSlot(uint32_t slotIndex);
  /// Destroys the Vulkan pipeline and compatibility render pass backing \p slotIndex, if any.
  /// @param slotIndex Render pipeline slot.
  void destroyRenderPipelineSlot(uint32_t slotIndex);
  /// Destroys the Vulkan compute pipeline backing \p slotIndex, if any.
  /// @param slotIndex Compute pipeline slot.
  void destroyComputePipelineSlot(uint32_t slotIndex);

  /// Resolves both shader modules a render pipeline references. Returns false when either slot
  /// has no Vulkan module.
  /// @param descriptor Render pipeline descriptor.
  /// @param vertexModule Set to the vertex stage module on success.
  /// @param fragmentModule Set to the fragment stage module on success.
  bool lookupShaderModules(const RenderPipelineDescriptor& descriptor, VkShaderModule& vertexModule,
                           VkShaderModule& fragmentModule) const {
    const uint32_t vertexModuleSlot = descriptor.vertex.module.slotIndex();
    const uint32_t fragmentModuleSlot = descriptor.fragment.module.slotIndex();
    vertexModule =
        vertexModuleSlot < shaderModules.size() ? shaderModules[vertexModuleSlot] : VK_NULL_HANDLE;
    fragmentModule = fragmentModuleSlot < shaderModules.size() ? shaderModules[fragmentModuleSlot]
                                                               : VK_NULL_HANDLE;
    return vertexModule != VK_NULL_HANDLE && fragmentModule != VK_NULL_HANDLE;
  }

  /// Resolves the Vulkan object one bind group entry references and points \p write at the
  /// descriptor info describing it. Fails closed when the entry does not resolve.
  /// @param entry Bind group entry to resolve.
  /// @param index Entry index, selecting the info slot backing \p write.
  /// @param bufferInfos Storage for buffer descriptor infos, indexed by entry.
  /// @param imageInfos Storage for image descriptor infos, indexed by entry.
  /// @param record Bind group record receiving the texture slots the entry references.
  /// @param write Descriptor write to point at the resolved info, carrying the descriptor type.
  Status bindDescriptorResource(const BindGroupEntry& entry, size_t index,
                                std::vector<VkDescriptorBufferInfo>& bufferInfos,
                                std::vector<VkDescriptorImageInfo>& imageInfos,
                                BindGroupRecord& record, VkWriteDescriptorSet& write);
};

/// @endcond

}  // namespace donner::gpu::vulkan
